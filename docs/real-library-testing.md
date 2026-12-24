# Test module facades against installed libraries

The [test catalog](../tests/library_matrix/catalog.tsv) describes the headers, package metadata, fallback flags and functional checks. The runner is a C++23 `cxx_execute` script. It uses GNU time, pkg-config, CMake for configured targets, and the two built project executables. Each case publishes into its own temporary registry and keeps its compiler output, generated source, metadata and cache alongside its results. HOME stays available to the toolchains and installed libraries. The runner makes no package installations.

```sh
build/cxx_execute tests/library_matrix/run.cpp build/cxx_execute build/cxx_make_module \
  --case zlib --case zstd --case uv --case pcre2_combined --interop --jobs 4
```

Omit `--case` for the full matrix. Repeat `--case` or `--category` to filter. By default the newest detected Clang extracts the AST, validates the interface and runs the consumer. Pass `--compiler` for each additional consumer compiler and `--ast-compiler` to pin the Clang extraction driver. The optional GCC 16 installation under `~/.local/gcc-16` is inventoried and can be selected by path.

```sh
build/cxx_execute tests/library_matrix/run.cpp build/cxx_execute build/cxx_make_module \
  --compiler /usr/bin/g++-14 --compiler "$HOME/.local/gcc-16/usr/bin/g++-16" \
  --case zlib --case eigen --case leptonica
```

The runner consults pkg-config, configured CMake targets, compiler header paths described by the catalog, and headers under standard and custom prefixes. Use `--prefix` repeatedly for installations with a private prefix. Use `--automatic` to exercise the generator's implicit header selection. Failed automatic discovery gives a separate result from generation with an explicit umbrella. The Markdown and JSON reports list missing development packages. `--rerun /path/to/report.json` uses the failed case/compiler pairs. Supply the same variant and prefix options on the rerun. `--allow-failures` keeps the exit status successful after recording failures when collecting an exploratory matrix.

Pass `--standard=c++20` for C++20, or select one `--macros` mode and one `--ast-pch` mode per run. `--warm-generation` repeats successful generation in the same AST cache and compares the interface bytes. The independent consumer rerun records whether the binary cache hit. `--compare CASE=FILE` forwards an installed or local reference module to the generator. The runner finds the packaged Vulkan-Hpp interface in `/usr/include/vulkan/vulkan.cppm` when present. `--reference-run` also builds its consumer against that reference.

The traditional consumer receives compile and link options from discovery. The import-only consumer links through the published `.pc` with no linker flags on the command line. `--interop` adds both same-unit header/import orders and a mixed multi-unit executable. For libpng and OpenCV, the import-only result determines compatibility. The original-header combinations and the generated `.inc` probes have separate results. Use the generated `.inc` for preprocessor macros that the consumer needs. The C++20 and GCC profiles can be run independently of the C++23/Clang profile. Libraries that need a display are tested through display-independent APIs.

Each command has a timeout. The runner limits concurrent cases by CPU affinity and available memory and terminates the case's process session on timeout or interruption. The JSON records commands, warnings, durations, exit statuses and artifact locations, including those of rejected interfaces. GNU time reports peak RSS in KiB for the command and its waited-on descendants. This measures a process peak. AST dump time includes streaming and parsing. The generator reports preprocessing and PCH phases when applicable. A successful interface without a functional check contributes a `PARTIAL_PASS`.

## PCRE2

The matrix generates `pcre2` and `pcre2_8b` with width 8, plus `pcre2_16b` and `pcre2_32b` with the matching pkg-config names. `pcre2_explicit` uses width zero and its published metadata links all three libraries. Consumers compile and execute a regex with each width. The coexistence case imports all three facades and calls the suffixed APIs. It also tests a local `pcre2` module that re-exports the installed `pcre2_8b` provider.

The public unsuffixed spellings in PCRE2's header are macros selected by `PCRE2_CODE_UNIT_WIDTH`. The compatibility-header case selects one width per translation unit. Use the suffixed functions and types when a single translation unit needs multiple widths. See the [module discovery guide](module-discovery.md) for include lookup of generated headers.

## CTest and CI

```sh
cmake -S . -B build -DENABLE_LIBRARY_MATRIX=ON \
  '-DCXX_EXECUTE_LIBRARY_MATRIX_ARGS=--case;zlib;--case;pcre2_combined;--jobs;2'
cmake --build build
ctest --test-dir build -L real-libraries --output-on-failure
```

The default CTest suite remains independent of this extended run. The library smoke job also runs a small matrix with its installed apt dependencies, attaches the Markdown summary, and preserves the reports, command logs and generated interfaces as an artifact.

The [compatibility snapshot](module-compatibility.md) records results and limitations observed on the local toolchains.

## Generate missing facades in a batch

`tools/migrate_libraries.sh` checks the module providers visible to
`cxx_execute` and the installed library metadata. It uses the test catalog
for known headers and compiler settings. Use `--all-pkg-config` to also
try the generator's automatic header discovery for other installed packages.

```sh
tools/migrate_libraries.sh --plan
tools/migrate_libraries.sh --only zlib --only png --output ./facades
tools/migrate_libraries.sh --only zlib --publish
```

The script requires Bash, jq, pkg-config, Clang, and the project executables.
Use `--generator` and `--launcher` to select a build outside PATH.
Use `--prefix` for additional installations. Each run writes a TSV inventory
and individual diagnostics to its log directory. Generation stays in the
output directory by default. `--publish` writes validated facades to the
current registry. Existing module providers and registry entries are skipped.
