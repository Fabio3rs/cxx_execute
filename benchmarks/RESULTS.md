# Performance results

These measurements describe the listed workloads, toolchains, and cache
states. See the [reproduction commands](#reproducing-the-benchmarks) and the
JSON linked from each study for individual samples.

## Local results — October 14, 2026

AMD Ryzen 9 5900X, Linux 6.14.0-1020-oem, x86-64, and glibc 2.39. The Release
launcher was built with GCC 13.3. Runs used NativeLab MCP on a shared host,
without CPU isolation or concurrent builds and tests. Each scenario used
three warmups and twenty samples.

- GCC: `g++ (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0`.
- Clang: `clang version 21.0.0git (https://github.com/llvm/llvm-project.git 3bd3e06f3fe418e24af65457877f40cee0544f9d)`.

Launcher SHA-256:
`08f4e9334fb97b683096dcc46097ce03ca489c5a06e60904f8a6bfb3f73341c2`.

### Time to main

The original Python harness timed from before spawning the launcher to
receiving a marker emitted at the start of `main`. The interval includes
process creation, scheduling, validation, and any compilation. Cold runs
cleared the launcher cache while leaving the Linux page cache alone. The
fixture in `benchmarks/benchmark.cpp` uses a vector, a string, and a local
header.

| Scenario | GCC median / p95 (ms) | Clang median / p95 (ms) |
| --- | ---: | ---: |
| Cache hit | 29.76 / 30.92 | 29.59 / 30.72 |
| First full run | 3960.47 / 4200.00 | 4109.63 / 4211.72 |
| Rebuild without PCH | 567.75 / 581.29 | 688.29 / 698.89 |
| Rebuild with prepared PCH | 615.14 / 635.60 | 825.71 / 847.99 |
| Script edit | 627.17 / 647.46 | 819.44 / 835.59 |
| Local header edit | 637.93 / 664.55 | 869.40 / 921.06 |

Minimum startup with `--version`, including process creation, was 1.09 ms
median and 1.25 ms p95.

### Compiler flags

Each profile changes one option against `-std=c++23 -O0`. `-O2` changes
optimization. The `-pipe` and lld profiles keep `-O0`. Rebuilds preserve
the prepared PCH when applicable. Values are median / p95 in milliseconds.

| Compiler | Profile | Without PCH | Prepared PCH |
| --- | --- | ---: | ---: |
| GCC | base | 567.75 / 581.29 | 615.14 / 635.60 |
| GCC | O2 | 588.68 / 601.50 | 634.28 / 644.13 |
| GCC | pipe | 556.11 / 571.48 | 619.08 / 633.91 |
| GCC | lld | 543.07 / 556.63 | 599.13 / 619.34 |
| Clang | base | 688.29 / 698.89 | 825.71 / 847.99 |
| Clang | O2 | 708.89 / 728.81 | 859.12 / 881.73 |
| Clang | pipe | 677.44 / 695.88 | 826.31 / 845.21 |
| Clang | lld | 670.58 / 689.56 | 813.27 / 840.93 |

### Phases and sizes

The first-run scenario measures compilation and linking together. Median
phase times can sum to less than total wall time because the latter also
includes search directory capture and other coordination. Sizes were
measured after the last cold run.

| Compiler | PCH generation (ms) | Compile + link (ms) | PCH (MiB) | Binary (KiB) | Cache (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| GCC | 3064.71 | 327.01 | 89.98 | 40.09 | 92.04 |
| Clang | 1860.93 | 468.09 | 17.24 | 36.31 | 19.31 |

The executable cache avoided compiler startup. External file and
directory validation dominated the hit cost. The broad default PCH made
this small program slower to rebuild on both compilers. [Baseline data](results.json) · [Flag data](flags-results.json)

### Executable-hit profile — October 14, 2026, 21:00 BRT

The same program and Release launcher were profiled via NativeLab with
isolated caches, three warmups, and thirty samples per case. Timing runs
used a warm page cache, with no tracing or CPU isolation. PCH status
identifies how the executable was built. Hits did not compile or load PCHs.

| Executable | Time to main, median / p95 (ms) | Launcher time to exec (ms) | Lookup (ms) | Compiler identity (ms) |
| --- | ---: | ---: | ---: | ---: |
| GCC with PCH | 30.06 / 32.53 | 27.39 | 26.71 | 0.46 |
| GCC without PCH | 28.17 / 30.66 | 25.90 | 25.26 | 0.46 |
| Clang with PCH | 29.50 / 32.97 | 27.07 | 26.45 | 0.41 |
| Clang without PCH | 28.00 / 31.48 | 25.64 | 25.00 | 0.42 |

Lookup took about 97.5% of the launcher's internal time for GCC with PCH.
That manifest held 1,058,855 bytes, 3,750 directories, and 343 files. Without
the PCH it held the same directories and 194 files.

The GCC PCH hit trace counted 8,342 `newfstatat`, 366 `readlink`,
144 `read`, 16 `openat`, and two `flock` calls. `newfstatat` accounted
for 90.91% of the syscall time measured under strace. Each lock took about
9 microseconds, with no evidence of contention in the sequential run.
The hit performed no sync, rename, directory enumeration, or compilation.
It opened runtime libraries, the source, two manifests, locks, and the
binary. It did not reread header or PCH contents.

A microbenchmark linked to the production library isolated operations on
the GCC PCH manifest with three warmups and thirty untraced samples per
phase.

| Operation | Median (ms) |
| --- | ---: |
| Read and parse manifest | 0.95 |
| Parse bytes already in memory | 0.68 |
| Validate whole manifest | 21.54 |
| Validate directories only | 19.51 |
| Validate files only | 1.79 |

The isolated phases used warm copies and caches in one process. Removing
entries for diagnosis does not define a valid cache policy. Callgrind
identified path resolution, fingerprinting, string allocation, and
serialization as CPU costs. Its instruction counts do not measure kernel
time. Search-directory validation in `Manifest::valid` in
`src/dependency.cpp` was the bottleneck. It checks for newly shadowing
headers and visits ancestors while resolving paths, so even a small script
pays for a large include tree. Moving cache artifacts into memory would
leave the external metadata lookups in place. The profile motivated both
reducing redundant validation and offering a direct cache policy.

Reproduce from the repository root using NativeLab or an environment with
tracing privileges.

```bash
cxx_execute benchmarks/profile_cache.cpp build/cxx_execute --validate-external --output benchmarks/cache-profile-full
g++ -O3 -std=c++23 -Iinclude benchmarks/profile_manifest.cpp build/libcxx_execute_lib.a -o build/profile_manifest
# Use the bin-* manifest from the isolated cache reported in results.json.
manifest=/path/to/cache/cxx_execute/metadata/bin-KEY
build/profile_manifest "$manifest"
valgrind --tool=callgrind --callgrind-out-file=/tmp/manifest.callgrind \
  build/profile_manifest "$manifest"
```

The installed `perf` lacked a backend for the host kernel. Callgrind
injected `LD_PRELOAD` and caused a cache bypass when run directly on the
launcher, so its profile used the microbenchmark. The historical
`benchmarks/cache-profile/` working directory held `results.json`,
`manifest-phases.csv`, and `g++-pch-strace-summary.txt`. The commands
above generate new captures locally.

### Direct hits and optional PCH — October 14, 2026, 21:00 BRT

After profiling, the defaults changed to
`validate_external_dependencies = false` and `pch = false`. External
validation remained available in configuration. PCH could be enabled with
`pch = true`, `--pch-default`, or `--pch HEADER`. With external validation
disabled, changes to external files require a rebuild. Rebuilds still
validate any reused PCH.

The direct path reads a record of about 600 bytes before compiler identity
discovery. Source content, effective options, working directory, and build
environment contribute to the key. It validates executable permissions,
symlinks, and integrity. Misses, forced builds, and builds with external
validation use the full lookup.

The comparison used the same Release launcher, sequential NativeLab runs,
three warmups and thirty samples per case, a warm page cache, and no CPU
isolation or concurrent builds. Time to `main` includes spawning and
scheduling.

| Executable | Direct, median / p95 (ms) | External validation, median / p95 (ms) | Direct launcher time to exec (ms) |
| --- | ---: | ---: | ---: |
| g++-pch | 2.01 / 2.31 | 29.19 / 31.23 | 0.228 |
| g++-no-pch | 2.06 / 2.39 | 28.93 / 32.03 | 0.239 |
| clang++-pch | 2.05 / 2.38 | 31.21 / 32.71 | 0.248 |
| clang++-no-pch | 1.98 / 2.25 | 29.18 / 31.03 | 0.224 |

The GCC direct hit without PCH spent 0.053 ms in lookup, median. Strace
counted 26 `newfstatat` calls and 213 syscalls in total, compared with
8,044 `newfstatat` calls in the original profile without PCH. The trace
test verifies that a hit avoids `/usr/include` and the
`metadata/compiler-*` and `metadata/bin-*` records. The with-PCH profile
explicitly enables `--pch-default`.

The Release build, unit tests, 29 real GCC/Clang integration cases,
clang-format, and `git diff --check` passed. Tests covered the external
validation policy, configuration precedence, execution after compiler
removal, forced rebuilds, PCH defaults and overrides, damaged artifacts,
concurrency, and collection. These commands produce separate local
`results.json` reports and compressed traces for direct and externally
validated hits.

```bash
cxx_execute benchmarks/profile_cache.cpp build/cxx_execute --output benchmarks/cache-profile-direct
cxx_execute benchmarks/profile_cache.cpp build/cxx_execute --validate-external --output benchmarks/cache-profile-full
```

### C++ benchmark harness

The historical numbers above came from the original Python harness.
Reproduction now uses C++ scripts run by the launcher. They spawn with
`posix_spawnp`, save diagnostics to private files, and keep the pipe marker
at the start of `main`. New reports describe the method in `measurement`.
Parent-process overhead can differ from the historical results.

## Goal 1 — Correctness, optimization, and architecture — December 8, 2026

AMD Ryzen 9 5900X (12 cores, 24 threads, SHA-NI), 125 GB RAM, btrfs on LUKS,
Linux 6.14.0-1020-oem, glibc 2.39. The launchers were Release GCC 14.2
builds. The measured compilers were GCC 13.3 and Clang 23.1.2. Runs alternated
between commit `b995610` and the end of Goal 1 on a shared host with no
CPU isolation. Values average the medians of two rounds of ten samples,
after two warmups. [Before](goal1-before.json) · [After](goal1-after.json)

### Time to main (ms)

| Scenario | GCC before | GCC after | Clang before | Clang after |
| --- | ---: | ---: | ---: | ---: |
| Direct hit (default) | 2.01 | 2.04 | 2.00 | 2.05 |
| Hit with external validation | 26.67 | 7.63 (−71%) | 25.81 | 7.37 (−71%) |
| Toolchain discovery (miss) | 626.62 | 328.84 (−48%) | 1784.65 | 398.26 (−78%) |
| Rebuild without PCH | 346.98 | 279.11 (−20%) | 317.67 | 243.74 (−23%) |
| PCH construction | 2730.32 | 2327.74 (−15%) | 1416.06 | 1228.43 (−13%) |
| First run (cold) | 2993.89 | 2333.72 (−22%) | 2900.95 | 1384.21 (−52%) |

Three additional interleaved rounds of forty direct hits measured medians of
2.00–2.03 ms before and after on both compilers, with p95 of 2.15–2.26 ms.
That path starts no worker, scanner, or compiler.

### Clang discovery phases (ms)

| Phase | Before | After |
| --- | ---: | ---: |
| Compiler identity | 1472.27 | 155.34 (probes 52.4, closure 1.2, hashing 88.4) |
| Validation + publication | 96.19 | 22.02 |
| Compile + link | 212.23 | 215.69 |
| Cache cleanup | — | 0.33 |

### Measured decisions

| Decision | Measurement | Result |
| --- | --- | --- |
| Hash | PicoSHA2 173 MB/s, portable SHA-256 362, SHA-NI 2263, OpenSSL 2278, XXH3-128 23361 | SHA-NI with portable fallback. XXH3 lacks collision resistance and loading OpenSSL's libcrypto adds direct-hit cost |
| stat | 4,125 paths. stat+lstat 11.35 ms, lstat 5.63, statx matched lstat, fstatat with O_PATH 7.47 | One lstat per path, with memoized ancestors |
| Parallel validation | lstat with 1/2/4/8/12/24 threads took 5.63/3.58/1.90/1.05/0.91/0.98 ms. Creating and joining 8 threads took 0.18 ms | Parallel beyond 512 records, in chunks of 64 |
| `--jobs` | At 1/2/4/8/12/24 jobs, external hits took 12.9/10.8/8.7/8.5/8.5/8.8 ms and Clang identity took 281/158/156/156/155/155 ms | `auto` = min(CPUs, 8) |
| Clang PCH | `-fpch-validate-input-files-content` during construction and use | Timestamp-only changes no longer force a rebuild |
| Manifest | Parse 1.01 → 0.46 ms. Validation 21.5 ms (format 1) → 6.5 ms sequential / 2.2 ms parallel | Typed binary format 2 |

The broad PCH still made rebuilding this small program slower. The direct
hit never creates validation workers.

## Goal 2 — Dependency and package discovery — December 8, 2026

The same Ryzen 9 5900X ran the GCC 14.2 Release launcher. Each value is the
median of fifteen full invocations including stored toolchain identification.
Cases within a group were interleaved after two warmups. Compilers were
`g++-14` 14.2 and `clang++` / `clang-scan-deps` 23.1.2. Reproduce with
`cxx_execute benchmarks/scan_benchmark.cpp LAUNCHER 15 out.json`.
[Raw data](goal2-results.json)

### Single unit (ms)

| Scan | GCC 14 | Clang 23 |
| --- | ---: | ---: |
| Conventional `-M -MG` (unit with `<iostream>`, `<vector>`, `<map>`, and four local headers) | 62.81 | 52.25 |
| P1689 + depfile, same unit | 85.71 | 62.67 |
| P1689 + depfile, module interface | 52.18 | 43.94 |
| Stored result (hit) | 7.49 | 7.86 |

P1689 added 37% on GCC (with `-fmodules-ts`) and 20% on Clang compared
with conventional preprocessing. Automatic selection uses it for module
units. A stored result validates the files read and search directories.

### Sixteen module interfaces (ms)

| Configuration | `--jobs 1` | `--jobs auto` (8) |
| --- | ---: | ---: |
| GCC 14, one process per unit | 754.36 | 115.16 |
| Clang, one process per unit | 544.28 | 87.40 |
| Clang, one compilation database | 269.07 | 86.48 |
| Clang, stored results | — | 37.91 |

One Clang compilation database shared file and directive caches, roughly
halving sequential work with similar wall time at eight jobs. The launcher
batches multiple uncached units and falls back to individual scans if the
batch fails. The results agree with isolated scans and include provider
paths.

### Package operations (ms)

| Operation | Median |
| --- | ---: |
| `dpkg-query -S '*/curl/curl.h'` (reference) | 1701.98 |
| `packages find curl/curl.h`, direct file-list search (6,091 lists, 137 MB) | 58.89 |
| Same lookup with SQLite index (freshness check 0.014 ms, query < 1 ms) | 9.23 |
| Same lookup with cached resolution | 2.06 |
| Build the index from scratch (608,684 paths, 40 MB) | 1297.02 |
| `packages resolve libcurl` (pkg-config) | 7.18 |
| Same resolution, cached | 1.96 |
| `scan --resolve` with libxml2 and SDL2 outside the default include paths | 215.23 |
| Same scan with cached resolutions | 75.21 |

A repeated `scan --resolve` still performs the initial partial scan for
missing includes, then reuses the cached complete result. Two index lookups
take one query each. An earlier three-sample run agreed within 3%.

### Measured decisions

| Decision | Measurement | Result |
| --- | --- | --- |
| Reverse dpkg index | Direct search 47 ms per header (warm page cache), `dpkg-query -S` 1.1–1.8 s, stat across 6,091 lists 15 ms, query 0.25 ms | SQLite via `dlopen`; freshness checks of dpkg `info/` and `status`; incremental updates for paths under `include/` |
| Index format | Single table 117 MB, normalized directories and packages 40 MB | Normalized, with compaction when more than 25% of pages are free |
| Concurrent indexing | Six simultaneous builds | One writer, the others wait on the lock and reuse the index; `integrity_check` passed with no duplicates |
| Clang batching | For 17 units, one process took 129 ms at `-j1` and 17 processes took 415 ms; both took 57 ms with eight jobs | Compilation database for uncached Clang units |
| Executable cache modes | `source` hit 2.15 ms (2.21 before), `exists` 2.08, `strict` 7.22 (7.26 before) | `--cache=off`, `--cache=exists`, `--cache=source`, and `--cache=strict`; default hits stayed level |

## Goal 3 — Runtime build policies — December 9, 2026

The same Ryzen 9 5900X ran the GCC 14.2 Release launcher and measured GCC
14.2 and Clang/clang-scan-deps 23.1.2. Times are medians over fifteen
invocations from spawn until the trivial program exits. Cases were
interleaved after two interleaved warmups. Both launchers were built alike,
with `0ed1213` as the baseline. Reproduce with
`cxx_execute benchmarks/build_benchmark.cpp LAUNCHER 15 out.json BASELINE`.
[Raw data](goal3-results.json)

### Direct hits (ms)

| Case | GCC 14 | Clang 23 |
| --- | ---: | ---: |
| Single unit, no policy | 2.20 | 2.23 |
| Single unit, baseline (before Goal 3) | 2.15 | 2.27 |
| Single unit, `--dependency-tracking` | 2.22 | 2.09 |
| Single unit, `--cache=strict` | 7.60 | 7.37 |
| Eight units (`--source`) | 2.49 | 2.45 |
| Eight units, workspace store | 2.34 | 2.26 |
| Seven modules + importer (`--modules`) | 1.89 | 2.34 |

Default hits differed from baseline by at most 0.05 ms, within sample
variation. The direct receipt is read before policy stages. The integration
trace confirmed no compiler, scanner, worker, or package lookup. Strict
hits stayed near 7.5 ms, compared with 7.22 ms in Goal 2.

### Full rebuilds with cached scan and toolchain (ms)

| Case | GCC 14 | Clang 23 |
| --- | ---: | ---: |
| Single unit, no policy | 300.26 | 285.53 |
| Single unit, dependency tracking | 307.19 | 304.63 |
| Eight units, `--jobs 1` | 1887.19 | 1469.78 |
| Eight units, `--jobs auto` | 361.86 | 312.00 |
| Seven modules + importer, `--jobs 1` | 271.77 | 354.90 |
| Seven modules + importer, `--jobs auto` | 143.79 | 199.18 |

Stored dependency tracking took 7–19 ms for validation and planning.
Parallel scheduling sped up the eight-unit case by 5.2× with GCC and 4.7×
with Clang. The module chain m0 → m1 → m2 limited speedup to 1.9×.

### Incremental builds, one fresh edit per sample (ms)

| Edit | GCC 14 | Clang 23 |
| --- | ---: | ---: |
| One of eight units | 338.86 | 308.75 |
| Function body in a leaf module interface | 263.56 | 338.26 |
| Root interface in a chain (three interfaces + importer) | 321.07 | 371.57 |

Only the edited unit recompiles, with the link reusing remaining objects.
A body-only edit in a GCC interface can produce the same CMI with
`SOURCE_DATE_EPOCH` fixed, preserving importer objects. Clang includes the
source digest in its BMI and recompiles the importer (about 75 ms more).
Before normalizing the timestamp, GCC also rebuilt importers when the
interface was rebuilt in another second.

### Auto-link with system libcurl and SQLite (ms)

| Case | Median |
| --- | ---: |
| `--auto-link`, build with cached scan and package resolutions | 216.48 |
| `--package=libcurl --package=sqlite3`, build | 194.18 |
| `--lib=-lcurl --lib=-lsqlite3`, build | 194.01 |
| `--auto-link`, direct hit | 5.18 |

Auto-link added about 22 ms to the build for scan validation, cached
package lookups, and linker depfile confirmation. A separate thirty-run
test measured hits of 4.27 ms with auto-link and 4.30 ms with explicit
flags. The executable alone spent 3.18 ms loading libcurl and dependencies.

### Measured decisions

| Decision | Measurement | Result |
| --- | --- | --- |
| Direct receipt before build phases | Hits with policies took 2.1–2.5 ms, matching the default path | No measured hit overhead from policies |
| Reproducible GCC CMI | CMIs written in different seconds differed at byte 559 (`buildtime`); with `SOURCE_DATE_EPOCH` they matched | Imports reuse cached artifacts after body-only edits |
| Graph-based parallelism | Eight units 1887 → 362 ms; modules 272 → 144 ms | `run_graph` com `--jobs` |
| Interleaved benchmark warmups | An early version reported 236 ms for a `strict` hit because a later case created a workspace store and changed a search directory after warmup | Warm up in sample order and edit to unique content; alternating old content caused executable hits |

## Scripting baseline with generated fixtures — December 9, 2026

AMD Ryzen 9 5900X, 24 threads, Linux 6.14.0-1020-oem, shared host, no CPU
isolation. The measured toolchains were GCC 14.2.0 and Clang 23.1.2 built
with libc++ modules as installed by llvmup. Both Release launchers were built
with Clang 23.1.2.

- Current: `481603d` (include lookup tracking, initial fixes, and metrics),
  SHA-256 `a308fb88e3e01a99fc01e3f367cff7aefd52c2ee7afdd861e14d029d42a8f8c8`.
- Baseline: `567458f` (recursive search-directory inspection),
  SHA-256 `6bf9acaee6480634bb56aa0becefd509edd30d452853a2eb8faab5354c12919a`.

Two warmups and ten samples per case and launcher. Each sample measures
from process creation through the trivial program's exit. Cases and
launchers were interleaved sample by sample, in alternating order and
with separate caches. Values are median / p95 in milliseconds.
The harness is `benchmarks/scripting_benchmark.cpp`.
[Samples, phases, and metrics](scripting-results.json) · [llvmup](https://github.com/Fabio3rs/llvmup)

### Isolated script (GCC 14)

| Scenario | Current | Baseline |
| --- | ---: | ---: |
| Cold `source` (empty cache) | 411.0 / 443.6 | 393.6 / 424.2 |
| Warm `source` (`--rebuild`) | 346.2 / 371.0 | 335.1 / 359.2 |
| `source`, script edit | 351.2 / 375.5 | 338.8 / 351.7 |
| `source` hit | 2.78 / 2.96 | 2.90 / 3.16 |
| Cold `strict` | 419.4 / 447.0 | 588.6 / 617.5 |
| `strict`, script edit | 361.9 / 377.1 | 539.8 / 569.9 |
| `strict`, header edit | 360.4 / 388.9 | 527.9 / 556.8 |
| `strict` hit | 4.75 / 5.93 | 8.41 / 9.93 |
| Dependency tracking, script edit | 412.1 / 468.1 | 571.3 / 617.6 |
| Dependency tracking, hit | 2.88 / 3.35 | 2.77 / 3.18 |
| `source`, same script in a new directory | 413.0 / 445.8 | 394.8 / 423.5 |

Clang 23 showed a similar pattern. Strict hits took 4.60 versus 9.09 ms,
strict edits took 295.2 versus 466.1 ms, and a new directory took 454.9
versus 441.2 ms.

### Large directories and neighboring scripts (GCC 14)

| Fixture | Warm `strict` | `strict` hit | Warm dependency tracking |
| --- | ---: | ---: | ---: |
| 1,000 irrelevant directories | 345.6 · 554.9 | 5.01 · 9.50 | 330.3 · 336.6 |
| 10,000 | 340.7 · 850.2 | 4.80 · 19.50 | 331.0 · 339.5 |
| 20,000 | 354.4 · 877.6 | 5.11 · **883.5** | 354.6 · 960.0 |
| 100,000 | 349.3 · 849.2 | 4.75 · **847.1** | 339.8 · 919.1 |
| Repository (`.git`, `build/`, vendored dependencies) | 338.3 · 515.9 | 4.40 · 8.09 | 399.6 · 568.9 |
| 1,000 scripts in one directory | 348.0 · 512.4 | 4.56 · 8.49 | 334.0 · 552.3 |

Each pair is current · baseline median in milliseconds. At the recursive
search limit, the baseline's supposed strict hit became a full build.
With targeted probes the cost stayed flat across the tested directory
counts. Saving a neighboring script via rename kept the strict hit
(4.54 ms with 100 scripts, 4.84 ms with 1,000). The baseline rebuilt
(496.4 and 505.9 ms). Source hits and hits with dependency tracking took
2.5–3.0 ms across these fixtures on both launchers.

### Modules and import std

| Case | Current | Baseline |
| --- | ---: | ---: |
| GCC, edited script with a reused shared module | 149.5 / 156.7 | 365.3 / 375.7 |
| Clang, edited script with a reused shared module | 128.8 / 134.2 | 344.8 / 366.6 |
| GCC, `strict` hit with modules | 6.45 / 6.96 | 18.26 / 19.76 |
| Clang, `strict` hit with modules | 17.49 / 19.48 | 29.63 / 30.90 |
| `import std`, cold (builds `std`) | 2433.7 / 2665.6 | 2577.6 / 2705.0 |
| `import std`, edited script (cached `std`) | 441.9 / 511.7 | 634.9 / 685.7 |
| `import std`: hit | 3.01 / 3.17 | 2.79 / 3.08 |
| `import std`, same script in a new directory | 607.8 / 676.6 | 805.6 / 878.0 |

### Where the current build spends time

- A new directory for `import std` took 607.8 ms. Compiler identity cost
  158.6 ms, including 105.8 ms hashing 287 MiB of already known toolchain
  files. GCC spent 61.9 ms rediscovering its toolchain.
- Editing an `import std` script took 441.9 ms, with 340.3 ms for unit
  compilation and 48.4 ms for linking. Subprocess waits totaled 417 ms.
  Launcher work totaled 58 ms, including 12 ms for two scanner version
  subprocesses and 7.1 ms for the module graph (libc++ manifest query and
  rereading the `std` sources).
- The Clang strict module hit took 17.5 ms, of which scanner identification
  cost 10.8 ms. GCC skipped that step and took 6.45 ms. An ordinary strict
  hit took 4.75 ms, including 1.6 ms validating three manifests, with 206
  positive and 276 negative lookups and no hashing or subprocesses.
- A warm repository build with tracking took 399.6 ms, 61 ms more than
  `source`. The scan took 66.9 ms, including 30.3 ms for the scanner and
  the remainder for recording (329 files, 10.6 MiB hashed, plus lookups).
- Dependency validation and publication took 30–40 ms on warm strict
  builds and 32 ms in a new directory in `source` mode. Collection took
  1–3 ms for these small caches.

### Benchmark corrections

- Sharing caches made the current launcher read baseline manifests with
  directory records and 10,000 recursively visited entries. That yielded
  18 ms strict hits and rebuilds on neighboring saves. Each launcher now
  has its own cache and configuration.
- Separate edit counters generated repeated contents, making later edits
  accidental hits. A single counter now produces one fresh edit per
  sample before both launchers run.
- Fixed ordering made current hits appear 0.25 ms slower. In a separate
  run of 300 hits per launcher, both took about 1.5 ms overall and 0.28 ms
  to exec. The main benchmark now alternates order.


## Step 3.1 — Compiler identity independent of the script directory — December 9, 2026

Putting `-iquote <script directory>` and the working directory in the
compiler identity previously repeated the probes and file hashes for a
new script directory. That cost 62 ms with GCC and 159 ms for Clang
`import std`, of which 106 ms hashed 287 MiB. The launcher now adds the
script path after discovery and keys on the working directory only when
relative lookup requires it.

Groups `isolated` and `std`, six samples and one warmup. The current
launcher and `4ebf65a` were Release builds with Clang 23.1.2. Median / p95
in milliseconds.

| Case | Current | `4ebf65a` |
| --- | ---: | ---: |
| GCC, `source` in a new directory | 366.0 / 373.3 | 429.1 / 439.8 |
| GCC, warm `source` (reference) | 362.9 / 381.8 | 362.1 / 371.1 |
| Clang, `source` in a new directory | 288.4 / 312.7 | 456.4 / 466.7 |
| Clang, warm `source` (reference) | 293.4 / 326.1 | 291.9 / 315.5 |
| `import std`, new directory | 458.4 / 469.0 | 622.4 / 636.2 |
| `import std`, edited script (reference) | 457.2 / 484.0 | 454.2 / 482.2 |

A fresh script directory now costs about the same as a warm rebuild.
Source hits were 2.7–2.9 ms and strict hits 4.5–5.0 ms because they bypass
this discovery work.

## Step 3.2 — Sharing toolchain hashes across flag sets — December 9, 2026

A new configuration or flag can change macros, search paths, helpers, and
link settings, requiring new probes. Toolchain file records computed for
the same driver can now be reused when metadata and symlink targets
match. The `source new flags` benchmark uses a fresh `-D` per sample.
Six samples, median / p95 in milliseconds.

| Case | Current | Step 3.1 |
| --- | ---: | ---: |
| GCC: `source new flags` | 367.7 / 372.2 | 381.5 / 401.1 |
| GCC, warm `source` (reference) | 322.1 / 339.3 | 331.3 / 351.9 |
| Clang: `source new flags` | 373.6 / 386.8 | 457.2 / 497.6 |
| Clang, warm `source` (reference) | 299.8 / 321.9 | 299.5 / 322.2 |

With new flags, compiler identity took 42–44 ms on GCC and 62–68 ms on
Clang. Hashing was below 1 ms, with 19 and 15 files reused. Flag-dependent
probes accounted for 37 ms and 56–62 ms respectively. Reusing the
flag-independent probes would yield little wall-time benefit because those
already run in parallel with the probes on the critical path.

## Step 3.3 — Caching scanner selection and the libc++ manifest — December 9, 2026

Before this change the launcher identified `clang-scan-deps` with two
version commands, taking 10.8 ms even in strict module hits. Each build
with `import std` also queried `-print-library-module-manifest-path`,
adding about 7 ms to module graph work. Scanner selection is now cached by
toolchain identity and checked against scanner and directory metadata.
The manifest path is probed in parallel during compiler discovery.

Groups `modules` and `std`, eight samples and two warmups on a busier
host than earlier runs. Median / p95 in milliseconds.

| Case | Current | Step 3.2 |
| --- | ---: | ---: |
| Clang, `strict` hit with modules | 7.27 / 9.88 | 20.25 / 24.15 |
| GCC, `strict` hit with modules (reference) | 6.82 / 7.28 | 6.65 / 7.14 |
| Clang, edited script with reused module | 127.0 / 145.3 | 141.6 / 160.1 |
| `import std`, edited script | 499.7 / 520.0 | 515.3 / 542.2 |
| `import std`, new directory | 496.3 / 516.5 | 533.6 / 558.5 |
| `import std`, cold | 2826.3 / 2915.7 | 2787.5 / 2934.1 |

The Clang strict module hit reached the GCC range. The cold comparison
spent 2531 versus 2485 ms in Clang unit compilation of `std`. Launcher
phases were steady or lower and module graph time fell from 8.6 to 0.1 ms.

Hashing the 72 MB scanner binary on each identification was estimated to
cost 45 ms, using 331 MiB in 226 ms as the hashing reference. The 46 ms
cold difference was not isolated from compilation variance. The
implementation uses `stat` and repeats the version probes on a metadata
change, which cost about 11 ms.

## Step 4 — Amortized cache collection — December 9, 2026

The previous implementation walked the whole cache after every build,
at about 11 microseconds per cached script. The launcher now accumulates
published bytes in `metadata/collection` and scans the cache after
one-sixteenth of the byte limit, after 24 hours, or when the state is
missing or invalid.

The `cache N` group edits a script per sample with N synthetic 4 KiB
binaries under the byte limit. The due variant removes the state before
each sample. Eight samples, two warmups, median / p95 in milliseconds.
`Cache cleanup` includes removal of the job's temporary directory.

| N | Case | Current | `Cache cleanup` | Step 3 | `Cache cleanup` |
| ---: | --- | ---: | ---: | ---: | ---: |
| 1,000 | Collection deferred | 324.3 / 334.0 | 0.28 | 331.9 / 348.4 | 10.86 |
| 1,000 | Collection due | 327.3 / 333.1 | 11.01 | 329.7 / 334.1 | 11.12 |
| 10,000 | Collection deferred | 324.2 / 328.5 | 0.29 | 433.0 / 462.5 | 108.79 |
| 10,000 | Collection due | 435.9 / 447.6 | 109.65 | 433.5 / 445.0 | 109.81 |
| 50,000 | Collection deferred | 332.2 / 376.3 | 0.30 | 871.5 / 910.7 | 542.56 |
| 50,000 | Collection due | 875.0 / 915.9 | 545.30 | 880.2 / 941.0 | 549.43 |

With collection deferred, a regular build stayed flat as the cache grew.
When due, collection took about as long as before. In the isolated GCC
group, source hits were 2.58 versus 2.65 ms, strict hits 4.66 versus
4.49 ms, and script edits 321.5 versus 319.4 ms.

An initial implementation used `atomic_write` and two syncs, increasing
cleanup from around 0.3 ms to 1.7 ms even with an empty cache. Collection
state is a hint. Losing it in a crash causes the next build to collect.
The update now uses a rename without an `fsync`.

## Step 5 — Automatic modules and flag-free import std — December 10, 2026

The lexical module check runs even on hits to support `modules = auto`.
Comparison against Step 4 used six samples in GCC `isolated` and
`modules` groups, median / p95 in milliseconds.

| Case | Current | Step 4 |
| --- | ---: | ---: |
| `source` hit | 2.97 / 3.17 | 2.86 / 3.16 |
| `strict` hit | 5.08 / 5.82 | 5.08 / 5.49 |
| Dependency tracking, hit | 3.07 / 3.51 | 3.01 / 4.10 |
| `source`, script edit | 348.2 / 366.7 | 353.8 / 361.8 |
| Modules, hit | 2.98 / 4.72 | 3.12 / 4.41 |
| Modules, `strict` hit | 6.89 / 7.32 | 6.96 / 7.60 |

Differences were within variance. For a 21 KB script with 400 functions,
300 consecutive hits per launcher took 2.45–2.57 ms per execution.

With Clang 23 and libc++ in global configuration, the test script runs
directly as an executable script. Building `std` took about 2.4 s once
per toolchain, building another script using it about 440 ms, and a hit
about 3 ms. An `import std` in a header is invisible to the lexical check
of the script. It can require an initial failed traditional build followed
by the scan and module build. `modules = true` selects the module path
from the start.

## Step 6.5 — Compiler profiling with time-trace — December 10, 2026

The test investigated 300–400 ms of compilation for a script importing
an already-built `std`, using Clang 23.1.2 with libc++ and `-O0`.

```cpp
import std;
int main(){std::println("x {}", 1);}
```

The isolated compiler command ran in 0.37–0.40 s over three runs and used
147 MB RSS. `-ftime-trace` category totals overlap.

| Phase | ms |
| --- | ---: |
| `ExecuteCompiler` (total) | 435 |
| Frontend | 353 |
| Function instantiation (`PerformPendingInstantiations`) | 268–273 |
| Constraint satisfaction | 158 |
| Class instantiation | 32 |
| Script parsing | 18 |
| Loading the `std` BMI (`Module Load` / `ReadAST`) | 2.6 |
| Backend (code generation and `-O0` optimization) | 79 |

The 37 MB BMI loaded in 2.6 ms. The compiler spent most of the time
instantiating `std::format` and `std::println` for the script's types
and generating their code. A cached executable avoids the recompilation.
Pre-instantiating common formatting code would depend on the consumer's
types and format strings. Linking the two objects with libc++ and the
default `ld` took 50–60 ms.

## Step 6.2 — Dependency signatures — December 10, 2026

The earlier scanner key hashed the whole source. The dependency
signature now records directives and module/import lines with their
physical line numbers, letting a body edit reuse a scan result while
headers are still validated. The fallback hashes the entire source for
`_Pragma`, `__pragma`, and `__COUNTER__`, unterminated block comments
or raw strings, or continued module/import lines. See
[scan cache behavior](../docs/architecture.md#scan-cache-and-preprocessing-hazards).

Physical line numbers handle macros defined in headers that expand to
`__LINE__` in the script, where checking for that token in the script
alone missed cases. Inserting lines above a directive therefore costs a
new scan.

`--timings` for an edit of an `import std` script with Clang 23 and
libc++ showed `Dependency scan` dropping from 12.0–17.7 ms to 0.7–1.0 ms.
The comparison with Step 5 alternated launchers over fifteen samples.
Medians are in milliseconds. [Raw data](scripting-results-step6.json)

| Case | Step 5 | Step 6.2 |
| --- | ---: | ---: |
| g++-14 modules, edited script | 138.9 | 124.5 |
| clang++ modules, edited script | 110.8 | 100.5 |
| `import std`, edited script | 439.8 | 423.2 |
| Hits (modules, std, repository) | 2.8–6.7 | 2.9–6.5 |
| Repository, `--rebuild` with dependency tracking | 406.5 | 405.5 |

Executable hits bypass the scan and a forced rebuild still runs it.

### Steps 6.1, 6.3, and 6.4 evaluated

- **Persistent build plans.** After Step 6.2, the stages avoided by a
  persisted plan cost about 1 ms for the scan, 0.08 ms for the graph, and
  0.09 ms for planning on an edit. A hit already bypasses the plan and
  package resolution has its own cache. This offered little benefit for an
  additional versioned cache format.
- **Scanner internals.** Clang exposes no cross-process persistence for
  scanner directive or filesystem caches. When directives or headers
  change, the implementation batches multiple units into one process.
- **Intermediate artifacts.** Objects, BMIs, and PCHs already have caches.
  Loading the `std` BMI took 2.6 ms. Clangd's preamble supports analysis,
  while the dominant remaining costs are consumer-specific instantiation,
  code generation, and linking (50–60 ms). No additional artifact was
  introduced.

## Module facades for existing libraries

### Baseline before facade generation

Baseline `d62fb30`, GCC 14, Clang 23.1.2, ten samples and two warmups
per case with no other load. Six CTest suites passed in 112 s and GCC 14
built without warnings. [Raw data](scripting-results-modgen-baseline.json)

| Case (median / p95, ms) | g++-14 | clang++ |
| --- | ---: | ---: |
| Isolated script, cold | 355.9 / 359.9 | 395.9 / 400.3 |
| Isolated script, warm (`--rebuild`) | 297.0 / 302.1 | 250.7 / 258.8 |
| Isolated script, edited | 300.6 / 302.6 | 249.7 / 255.8 |
| Direct hit (`source`) | 2.59 / 2.87 | 2.59 / 2.79 |
| `strict` hit | 4.39 / 4.62 | 4.28 / 4.51 |
| Shared module, edited script | 109.4 / 111.7 | 88.4 / 89.9 |
| Module hit / `strict` hit | 2.60 / 5.89 | 2.62 / 6.11 |
| `import std`, cold / edited / hit | — | 2233.5 / 372.9 / 2.62 |

With 100 or 1,000 sibling scripts, hits stayed at 2.3–2.7 ms (3.9–4.4 ms
in strict mode). With 50,000 entries, a build took 828 ms when collection
was due and 306 ms when deferred.

### Proofs of concept

Separate temporary builds and installations used xlnt 1.7.0 at `5e903160`
and CppRequests at `5786127`. The xlnt checkout already had modified
submodules and untracked files. Both input checkouts kept their original
status. The xlnt shared library used GCC 14 and C++23. CppRequests was
built with modules, POCO, and nlohmann/json.

AST output from `clang -fsyntax-only -Xclang -ast-dump=json`:

| TU | Full | `-skip-function-bodies` | Clang time / RSS |
| --- | ---: | ---: | ---: |
| `xlnt/xlnt.hpp` | 818 MB | 465 MB | 1.6 s / 137 MB |
| Seven CppRequests headers | 1845 MB | 894 MB | 2.6 s / 168 MB |

The default JSON DOM reader has a 64-level limit, and the dump reaches
depth 75 for xlnt and 123 for CppRequests. Volume also makes a DOM
impractical. Clang's JSONNodeDumper emits file and line fields only when
they change in document order. Skipped nodes affect this state while
`includedFrom` does not. The specialized reader traverses the stream
and materializes only namespace-scope declarations. The piped prototype
took 1.6 s for xlnt and 2.2 s for CppRequests. An AST filter reduced xlnt
to 24 MB but requires prior knowledge of namespaces and missed the
CppRequests API spread across namespaces and global scope.

The AST confirmed declaration IDs in `UsingShadowDecl.target` and
`UsingDirectiveDecl.nominatedNamespace`, independent using-declarations
for unscoped enumerators, syntax such as `export namespace a::inline v1`,
and deduction-guide templates that follow their class template. Namespace
scope non-inline `const` has internal linkage. Standard-library entities
are not re-exported automatically. Consumers still include or import the
standard library for operations such as `std::string`'s `operator!=`.

The xlnt prototype exported 124 names. A consumer created and reread an
XLSX containing cells, formulas, styles, dates, ranges, and merged cells,
including streamed reading. It passed on Clang 23 and GCC 14 and with
both header and module translation units. With the same explicit
dependency exports as the hand-written module, the CppRequests facade
matched all 168 names. All four upstream `tests/consumers/modules`
cases passed with Clang and a local HTTP server.

The xlnt streaming writer emitted the default workbook without the cells
using either headers or modules, so the test exercised the reader. GCC
14 crashed importing CppRequests' JSON variant with the manual module.
The generated prototype hit the separate CTAD bug for class templates
re-exported to another namespace, reproduced with a small fixture.

This baseline also exposed pre-existing launcher behavior. A non-system
`__has_include` in `xlnt/internal/features.hpp` forced object and
binary cache bypass and made each run compile again in 1.0–1.15 s.
A shared library in a private prefix linked but failed to load without
rpath. A cache ancestor writable by the group under umask 002 was
correctly rejected, though the diagnostic did not suggest a fix.

## Automatic module discovery — December 10, 2026

AMD Ryzen 9 5900X, Linux 6.14, GCC 14.2, system Clang, and Clang 23.1.2
with libc++ for `import std`. Runs used ten samples and two warmups per
case. Comparison interleaved the baseline launcher (`debb258`) and the
current launcher with separate caches.
[Comparison data](discovery-compare-results.json) · [Discovery data](discovery-results.json)

```sh
cxx_execute benchmarks/scripting_benchmark.cpp build/cxx_execute \
  --baseline /path/to/debb258/cxx_execute --groups isolated,siblings,modules,std \
  --scripts 100,1000 --gcc g++-14 --clang clang++ --std-clang /path/to/clang-23/bin/clang++
cxx_execute benchmarks/scripting_benchmark.cpp build/cxx_execute \
  --groups discovery --gcc g++-14 --clang clang++ --std-clang /path/to/clang-23/bin/clang++
```

### Existing cases (median, ms)

| Case | Before | After |
| --- | ---: | ---: |
| g++-14 source hit | 2.70 | 2.68 |
| g++-14 strict hit | 4.39 | 4.50 |
| clang++ source hit | 2.56 | 2.83 |
| 1,000 sibling scripts, `source` hit | 2.55 | 2.67 |
| 1,000 sibling scripts, `strict` hit | 4.36 | 4.22 |
| g++-14 modules (`--source`), hit | 2.66 | 2.52 |
| clang++ modules, edited script | 122.37 | 104.08 |
| `import std`, hit | 2.60 | 2.75 |
| `import std`, cold (`std` built) | 2245.95 | 2243.09 |
| g++-14 source cold | 370.95 | 371.68 |
| clang++ source cold | 518.19 | 540.19 |

Hit differences were within 0.3 ms, consistent with interleaved sample
variance. Direct hits performed zero searches and started zero
subprocesses. On Clang, initial discovery added about 20 ms (4%) for
probes that compile and import a test module. They run once per toolchain
identity. On GCC, the probes fit within the time taken by parallel
probing already underway.

### Discovery without explicit module, source, or package flags (median, ms)

| Case | g++-14 | clang++ | Subprocesses | Searches / indexes built / pkg-config queries |
| --- | ---: | ---: | --- | --- |
| Local module chain of two among 1,000 sibling scripts, cold | 189.8 | 498.0 | 31 / 33 | 2 / 0 / 0 |
| Local module, hit | 2.01 | 2.53 | 0 | 0 / 0 / 0 |
| Local module, `strict` hit | 5.65 | 6.03 | 0 | 2 / 0 / 0 |
| Edited local interface | 58.2 | 148.0 | 2 / 3 | 1 / 0 / 0 |
| Installed pkg-config module, hit | 2.57 | 2.68 | 0 | 0 / 0 / 0 |
| Installed module, `strict` hit | 8.53 | 8.79 | 0 | 1 / 0 / 0 |
| Installed module, new script (BMI reused) | 131.6 | 135.1 | 4 / 3 | 1 / 1 / 0 |
| `modules find` (cached package index) | 8.73 | 9.14 | 0 | 1 / 1 / 0 |
| Auto-link in `auto` mode, new sqlite3 script (link failure, package lookup, rebuild) | 112.6 | 196.4 | 3 | — |
| Auto-link in `auto` mode, edited script with cached hint | 56.9 | 95.7 | 1 | — |
| `import std` + local module + package (Clang 23, libc++), cold | — | 2409 | 46 | 3 / 2 / 4 |
| Same, script edited | — | 410.5 | 2 | 3 / 0 / 0 |
| Same, hit | — | 2.89 | 0 | 0 / 0 / 0 |

- Pkg-config indexed only files advertising modules and made four
  subprocess queries on the cold case. A new script using an installed
  module pays for scanning, lookup (5 ms), its object, and linking. The
  package BMI comes from the global store.
- The script directory index was rebuilt when sample setup created a
  subdirectory. Listing 1,000 entries for manifests took about 6 ms and
  occurred during builds.
- Strict hits validated the full receipt and repeated provider lookup
  without subprocesses. Provider lookup took 0.03 ms for the local case
  and 1.8 ms for the package case.
- The initial auto-link build paid for a failed link before package lookup.
  Its hint allowed the next GCC build to start with auto-link and finish
  in 57 ms instead of 113 ms.
- Cold samples clear the entire launcher cache. A separate benchmark
  group keeps them from cooling caches for the cases that follow.

## AST extraction with a precompiled prefix — December 10, 2026

The same machine used Clang 23.1.2 for AST extraction.
`ast_pch_benchmark.py` ran five samples and one warmup per variant.
xlnt 1.7.0 (`5e903160`) was installed from the local checkout with
`--build-install`. CppRequests `5786127` used POCO and nlohmann/json,
with the seven headers and prelude tested both with and without the six
explicit dependency exports. [Raw data](ast-pch-results.json)

```sh
g++-14 -O2 -std=c++23 -Iinclude -Isrc benchmarks/ast_dump_reader.cpp \
  build/libcxx_execute_lib.a -o build/ast_dump_reader
python3 benchmarks/ast_pch_benchmark.py --tool build/cxx_make_module \
  --reader build/ast_dump_reader --clang /path/to/clang-23/bin/clang++ \
  --xlnt /path/to/xlnt-prefix --cpprequests /path/to/cpprequests-prefix
```

All four variants used the same Clang. Output was piped into
`ast_dump_reader`, which uses the generator's streaming parser. Reader
CPU time excludes waiting for Clang. The generator selected the
precompiled prefix for variants 3 and 4.

The inventory contains package declarations in namespace scope and all
facade input fields except address-based IDs. The four variants matched
inventory digests and produced identical interfaces in each measured
case. `--ast-pch=verify` passed, and the CppRequests comparison with
explicit dependency exports still matched all 168 hand-written exports.

### xlnt (14 of 14 external headers precompiled)

| Variant | JSON | Clang (median / p95) | Reader CPU time | Clang RSS | Package declarations |
| --- | ---: | ---: | ---: | ---: | --- |
| 1. Full AST | 824 MB | 2.41 / 2.42 s | 1.42 s | 178 MB | 417 (`e16bbcd9`) |
| 2. `-skip-function-bodies` (baseline) | 471 MB | 1.54 / 1.57 s | 0.90 s | 133 MB | 417 (`e16bbcd9`) |
| 3. PCH | 36.9 MB | 0.51 / 0.52 s | 0.07 s | 138 MB | 417 (`e16bbcd9`) |
| 4. PCH + skip | 30.7 MB | 0.49 / 0.49 s | 0.07 s | 135 MB | 417 (`e16bbcd9`) |

Building the PCH took 0.64 s, produced 14 MB, and used 155 MB RSS.

### CppRequests (18 of 18 external headers precompiled)

| Variant | JSON | Clang (median / p95) | Reader CPU time | Clang RSS | Package declarations |
| --- | ---: | ---: | ---: | ---: | --- |
| 1. Full AST | 1848 MB | 4.92 / 5.03 s | 3.05 s | 256 MB | 201 (`d21ee775`) |
| 2. `-skip-function-bodies` (baseline) | 898 MB | 2.35 / 2.46 s | 1.50 s | 165 MB | 201 (`d21ee775`) |
| 3. PCH | 23.6 MB | 0.79 / 0.81 s | 0.04 s | 191 MB | 201 (`d21ee775`) |
| 4. PCH + skip | 4.5 MB | 0.62 / 0.63 s | 0.01 s | 175 MB | 201 (`d21ee775`) |

Building the PCH took 1.19 s, produced 25 MB, and used 229 MB RSS.
With the six dependency exports, `nlohmann/json.hpp` and `curl.h` stayed
in the dump and 16 of 18 headers entered the PCH. Variant 4 produced
370 MB in 1.06 s. Variant 2 still produced 898 MB in 2.31 s.

### End to end with validation disabled (median / p95)

| Library | `--ast-pch=off` (baseline) | PCH built (first run) | PCH reused | Break-even |
| --- | ---: | ---: | ---: | ---: |
| xlnt | 1.60 / 1.60 s | 1.38 / 1.42 s | 0.60 / 0.61 s | First run |
| CppRequests | 2.39 / 2.47 s | 2.07 / 2.12 s | 0.77 / 0.79 s | First run |
| CppRequests with dependency exports and `--compare` | 4.69 / 4.73 s | 4.54 / 4.59 s | 3.58 / 3.68 s | First run |

Amortized cost per run with a one-time PCH build:

| Runs | 1 | 2 | 5 | 10 |
| --- | ---: | ---: | ---: | ---: |
| xlnt | 1.38 s | 0.99 s | 0.75 s | 0.68 s |
| CppRequests | 2.07 s | 1.42 s | 1.03 s | 0.90 s |

With a reused PCH, xlnt took 90 ms for preprocessing analysis, 86 ms
for the second token comparison pass in parallel with dumping, 1 ms to
validate the PCH manifest, and 450 ms to dump the AST. CppRequests took
115, 115, 1, and 591 ms respectively. Peak RSS matched the earlier
135 MB and 175 MB figures for the AST pass, with PCH construction
peaking at 155 MB and 229 MB on first use.

### Measured decisions

- A smaller AST already saved time on the first run after counting PCH
  construction. `auto` became the default based on matching inventories,
  matching facades, `verify`, references to hand-written interfaces, and
  passing regression tests on the measured cases.
- A heuristic initially rejected external headers that read any prior
  package-context macro. It moved only six of fourteen xlnt headers
  because GCC 14's `<cstring>` rereads `<bits/version.h>` and redefines
  `__glibcxx_want_*` without changing the preprocessed output. Per-file
  token comparison costs another preprocessor pass (86–115 ms) and
  allowed fourteen of fourteen headers to move.
- Individual headers can remain in place while later headers move into
  the PCH. For the CppRequests dependency-export variant, comparison of
  the resulting order allowed sixteen of eighteen headers instead of
  fourteen.
- Finding dependency headers by source text avoided constructing a
  second PCH for the first run, cutting the dependency-export case from
  7.37 s to 4.54 s. Filtered dumping remains available for macro-generated
  names.
- Per-file token comparison does not account for all consequences of
  visibility changes. A non-dependent call in a declaration can see a
  larger overload set when an external header moves ahead of it.
  `--ast-pch=verify` compares generated results and found no differences
  in the measured cases. See the [generation guide](../docs/module-generation.md#ast-extraction-with-a-precompiled-prefix)
  for the scope of this comparison.

## Reproducing the benchmarks

Run from the repository root with a Release build, the measured
compilers, and `cxx_execute` on `PATH`. Avoid concurrent builds and tests.
The default harness uses three warmups and twenty samples and saves
samples, medians, p95, versions, commands, and sizes as JSON.

```sh
cxx_execute benchmarks/benchmark.cpp build/cxx_execute --profiles base
cxx_execute benchmarks/benchmark.cpp build/cxx_execute \
  --profiles O2,pipe,lld --scenarios no_pch,prepared_pch \
  --output /tmp/flags-results.json
```

The scripting harness generates an isolated script, directories with up
to 1,000 sibling scripts or 100,000 irrelevant directories, a repository
fixture, shared-module scripts, and an `import std` case in temporary
directories. A sample measures a full invocation. Per-sample
`--timings` and a separate `--metrics` run go into the report. With
`--baseline`, each launcher gets its own cache, sample order alternates,
and a new edit happens once before both launchers run.

```sh
cxx_execute benchmarks/scripting_benchmark.cpp build/cxx_execute \
  --samples 10 --baseline /path/to/baseline/cxx_execute \
  --std-clang /path/to/clang++ --output /tmp/scripting-results.json
```

## Standard-library providers and relocated GCC

Single wall-clock samples in milliseconds on the Linux x86-64 validation
host, using Clang 23.1.2 and the Ubuntu GCC 16.0.1 snapshot. Each row had
its own XDG cache and used the same program, which sums a small vector and
prints the result. The traditional and PCH runs used `<cstdio>`,
`<numeric>` and `<vector>`. The module runs used `import std;`.
A plain probe warmed the compiler identity for the second column of
measurements without constructing the PCH or the standard-library
module. The concurrent samples used two independent scripts and one
initially empty cache. The flags column adds a preprocessor definition.

| Clang 23.1.2 with system libstdc++ | Cold | Warm identity | New script | Edited script | Cached executable | Concurrent cold pair | Changed flags |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Traditional headers | 380.1 | 195.5 | 189.9 | 197.6 | 2.5 | 400.1 / 379.4 | 270.9 |
| PCH | 459.6 | 276.2 | 102.4 | 103.8 | 2.6 | 587.5 / 483.6 | 368.1 |
| Automatic experimental `std` | 1947.8 | 1766.6 | 114.9 | 99.3 | 2.7 | 1969.2 / 1972.1 | 1801.7 |

The standalone Clang header-unit experiment took 1389.7 ms to build
`bits/stdc++.h`, 75.3 ms to compile and link its consumer, and 1.6 ms to
execute. These measurements use direct compiler commands. The automatic
`std` run above started from an empty launcher cache and built its own
header unit and wrapper.

| Different STL or frontend | Cold | Warm identity | New script | Edited script | Cached executable | Concurrent cold pair | Changed flags |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Clang + private libstdc++ 16, official `std` | 2320.0 | 2117.3 | 102.9 | 97.6 | 3.2 | 2323.5 / 2323.2 | 2224.0 |
| Clang + libc++ 23, official `std` | 2055.3 | 1906.7 | 109.9 | 99.0 | 2.9 | 2032.1 / 2031.8 | 1933.9 |
| GCC 16 + private libstdc++ 16, native mapper | 3667.5 | 3477.6 | 406.9 | 386.4 | 3.2 | 3682.1 / 3673.9 | 3476.8 |

The concurrent module runs built one shared provider per configuration.
In the same launcher cache, switching from system libstdc++ to private
libstdc++ took 2189.0 ms, switching to libc++ took 1935.7 ms, and restoring
system libstdc++ reused the cached executable in 3.1 ms.

### Functional validation

- Clang + system libstdc++ ran the `std::println` shebang case with no
  launcher configuration. Independent and edited scripts reused the
  header unit and wrapper. A repeat reused the executable.
- Clang + libc++ ran `std::println` and `std.compat` with the installed
  manifest. ELF inspection and `ldd` identified the LLVM distribution's
  libc++, libc++abi, and libunwind.
- Clang + private libstdc++ ran `helloworld.cpp` with the installed relative
  manifest and the explicit GCC selector among the compiler flags.
  `readelf` showed a RUNPATH to the private directory. With
  `LD_LIBRARY_PATH` unset, `ldd` resolved both `libstdc++.so.6` and
  `libgcc_s.so.1` there. The integration test builds independent fixtures
  for absolute and relative manifest paths.
- GCC 16 + private libstdc++ built and shared a native CMI through the
  module mapper for a `std::puts` script and the vector workload. Separate
  driver probes compiled and ran an interface and consumer with both
  `-fmodules` and `-fmodules-ts` using `-fmodule-mapper`. The convenience
  option `--compile-std-module` also ran a `std::puts` consumer. The
  snapshot's `std::println` consumer emitted `.base64`, which the host
  GNU assembler 2.42 rejected.
- Default header-based scripts compiled and ran with system Clang 18,
  19, and 20 and system GCC 13.

To run the private-prefix fixtures, pass the paths for your installation
to CTest.

```sh
CXX_EXECUTE_TEST_CLANG=/path/to/clang++ \\
CXX_EXECUTE_TEST_GCC_ROOT=/path/to/private/gcc/usr \\
  ctest --test-dir build --output-on-failure -R std_toolchain_integration
```
