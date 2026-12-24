# Real-library module compatibility

This is a local snapshot from Ubuntu 24.04. Reproduce it using the [real-library runner](real-library-testing.md). The C++23 matrix covers generation, published metadata, executable consumers, cache reuse, both header/import orders, and mixed translation units. Combination cases share a private registry for the modules they exercise.

The snapshot uses LLVM 23.1.2 from llvmup. Supplemental runs use Clang 20.1.2, GCC 14.2.0 and experimental GCC 16.0.1. GCC 16 is available by explicit path. Its validation results concern the exact compiler build tested.

## Findings

- Explicit umbrella lookup now follows the AST compiler's include search. It resolves `pango/pangocairo.h` through the transitive package flags and resolves multiarch headers such as `ffi.h` and `gmp.h`. GLib keeps its dedicated package include directory when the facade has a different published name.
- Eigen 3.4.0 passes with Clang after filtering its internal-linkage variable template `fix`. yaml-cpp 0.8.0 passes after filtering namespace-scope const pointer objects. oneTBB 2021.11.0 passes with `--export-public-usings` and exercises `tbb::parallel_for`.
- Clang 23.1.2 reports a typedef redefinition for libpng 1.6.43 when the import precedes the header. The PNG round trip succeeds with a module-only consumer and with the header first.
- OpenCV 4.6.0 succeeds in a module-only consumer with the default wrappers. Import-first mixing can make `cvRound` ambiguous. The `opencv4_no_static` case passes both orders and mixed translation units with `--disable-wrap-static`.
- The installed RapidJSON 1.1.0 header assigns to a const member of `GenericStringRef`. Both the local and distribution copies reproduced the failure with Clang using only headers. `RAPIDJSON_NOMEMBERITERATORCLASS` targets iterator selection and leaves that error present. The installed simdjson 3.6.4 header reports missing formatter members in a traditional header build as well as in the facade build.
- CppRequests 0.1.0 exercises the library's rejection of an unsupported URL protocol without opening a socket. xlnt 1.6.1 uses a temporary prefix staged from the existing Debug build. Its staged pkg-config file was adjusted to use the temporary prefix and the actual `xlntd` library name. The xlnt consumer writes and reads a workbook cell in memory.

## PCRE2 and source compatibility

PCRE2 10.42 passed the width 8, 16, 32 and zero probes. The three width-specific modules passed together with the suffixed API and linked all three libraries through published metadata. A local default facade with `export import pcre2_8b;` passed. Clang reported a named-module attachment conflict when the combined consumer named the C++ adaptation of `PCRE2_MAJOR`. Both GCC probes diagnosed ambiguity. The combined consumer also passed with the generated compatibility header selecting width 8. For width-independent access, use the suffixed API or a width-zero facade with all three link dependencies.

The scanner's missing-header list lets the launcher resolve the registry's companion package before the first compilation. The functional tests cover zlib's `deflateInit` from `zlib.inc` and PCRE2's generic aliases from `pcre2-compat.inc`.

## Compiler profiles

Clang 20.1.2 with C++20 passed zlib, Zstandard, libuv, fmt, nlohmann/json, Eigen, GLib, GObject, Vulkan-Hpp and PCRE2 coexistence.

| Case | GCC 14.2.0 | GCC 16.0.1 |
|---|---|---|
| zlib, Zstandard, Leptonica, PCRE2 coexistence | PASS | PASS |
| fmt | Internal compiler error in module emission | System assembler rejects `.base64` |
| Eigen | Missing unnamed-enum values at import | TU-local entity exposure |
| GLib | PASS | System assembler rejects `.base64` in the consumer |

The GCC 16 profile used the local experimental driver with the system assembler from GNU Binutils 2.42. The existing Leptonica recipe enables `--gcc14-unnamed-enums`.

## AST and reference interfaces

The matrix exercised `auto`, `off`, `on` and `verify`. zlib, fmt, Abseil and Vulkan-Hpp reached verified equivalent PCH paths. nlohmann/json and OpenCV fell back after the prefix analysis detected affected using-declarations. Eigen fell back after token changes. Boost.Asio fell back because the prefix read a header also reached elsewhere. The warm runs reused the cached PCH when applicable and compared the generated interface bytes. Individual phase times, reasons, AST sizes and command RSS measurements are in the JSON. AST dump time measures streaming extraction and parsing together.

The installed Vulkan-Hpp 1.3.275 reference and the generated facade both ran the same loader-version probe. The explicit export comparison found 2,490 common names, 6,358 generated-only names and 143 reference-only names. The generated set includes Vulkan C names from the umbrella. The CppRequests reference had 162 common names, six reference-only names from dependencies, and zero generated-only names. Installed fmt and nlohmann/json supplied headers and build metadata. The local comparison used no official interface from those two packages.

## Clang 23.1.2 and C++23

86 cases. 81 passed, four recorded a failure, and one was skipped.

SDL3 was the only missing dependency (`libsdl3-dev`). Versions below come from package discovery or the corresponding installed headers.

| Case | Version | Discovery | Result | Exports | Adapted macros | Macros in `.inc` |
|---|---|---|---|---:|---:|---:|
| zlib | 1.3 | pkg-config | PASS | 319 | 122 | 95 |
| zstd | 1.5.5 | pkg-config | PASS | 141 | 68 | 59 |
| uv | 1.48.0 | pkg-config | PASS | 1820 | 1383 | 326 |
| pcre2 | 10.42 | pkg-config | PASS | 279 | 387 | 3 |
| pcre2_8b | 10.42 | pkg-config | PASS | 279 | 387 | 3 |
| pcre2_16b | 10.42 | pkg-config | PASS | 279 | 387 | 3 |
| pcre2_32b | 10.42 | pkg-config | PASS | 279 | 387 | 3 |
| pcre2_explicit | 10.42 | pkg-config | PASS | 279 | 294 | 1 |
| fmt | 9.1.0 | pkg-config | PASS | 85 | 20 | 30 |
| nlohmann_json | 3.11.3 | CMake | PASS | 25 | 6 | 86 |
| glm | 0.9.9.8 | pkg-config | PASS | 1131 | 174 | 3 |
| eigen | 3.4.0 | pkg-config | PASS | 652 | 97 | 116 |
| spdlog | 1.12.0 | pkg-config | PASS | 68 | 21 | 20 |
| glib | 2.80.0 | pkg-config | PASS | 3012 | 236 | 512 |
| gobject | 2.80.0 | pkg-config | PASS | 3666 | 215 | 887 |
| boost_asio | 1.83 | header | PASS | 440 | 182 | 88 |
| vulkan | 1.3.275 | pkg-config | PASS | 6309 | 1025 | 11 |
| vulkan_hpp | 1.3.275 | pkg-config | PASS | 8848 | 1033 | 14 |
| lz4 | 1.9.4 | pkg-config | PASS | 80 | 100 | 72 |
| brotli_enc | 1.1.0 | pkg-config | PASS | 46 | 20 | 20 |
| brotli_dec | 1.1.0 | pkg-config | PASS | 66 | 11 | 21 |
| png | 1.6.43 | pkg-config | FAIL_INTEROPERABILITY | 359 | 252 | 62 |
| jpeg | 2.1.5 | pkg-config | PASS | 111 | 29 | 3 |
| webp | 1.3.2 | pkg-config | PASS | 63 | 1 | 1 |
| archive | 3.7.2 | pkg-config | PASS | 649 | 531 | 122 |
| xml2 | 2.9.14 | pkg-config | PASS | 1811 | 17 | 16 |
| expat | 2.6.1 | pkg-config | PASS | 471 | 110 | 180 |
| yaml | 0.2.5 | pkg-config | PASS | 637 | 43 | 172 |
| git2 | 1.7.2 | pkg-config | PASS | 2029 | 522 | 201 |
| ffi | 3.4.6 | pkg-config | PASS | 62 | 58 | 49 |
| gmp | 6.3.0 | pkg-config | PASS | 44 | 411 | 149 |
| gmpxx | 6.3.0 | pkg-config | PASS | 1783 | 629 | 302 |
| gio | 2.80.0 | pkg-config | PASS | 3457 | 128 | 812 |
| usb | 1.0.27 | pkg-config | PASS | 284 | 28 | 1 |
| pq | 16.16 | pkg-config | PASS | 240 | 31 | 3 |
| ncurses | 6.4.20240113 | pkg-config | PASS | 837 | 334 | 306 |
| ncursesw | 6.4.20240113 | pkg-config | PASS | 584 | 229 | 207 |
| readline | 8.2 | pkg-config | PASS | 413 | 60 | 41 |
| absl | 20220623 | pkg-config | PASS | 31 | 37 | 38 |
| boost_beast | 1.83 | header | PASS | 3 | 3 | 4 |
| boost_system | 1.83 | header | PASS | 93 | 0 | 1 |
| boost_filesystem | 1.83 | header | PASS | 554 | 843 | 3596 |
| boost_graph | 1.83 | header | PASS | 374 | 1 | 4 |
| yaml_cpp | 0.8.0 | pkg-config | PASS | 111 | 0 | 0 |
| rapidjson | 1.1.0 | header | FAIL_MODULE_COMPILATION | 89 | 0 | 34 |
| simdjson | 3.6.4 | pkg-config | FAIL_MODULE_COMPILATION | 2789 | 0 | 0 |
| gtest | 1.14.0 | pkg-config | PASS | 92 | 38 | 176 |
| gmock | 1.14.0 | pkg-config | PASS | 144 | 17 | 369 |
| catch2 | 3.4.0 | pkg-config | PASS | 362 | 5 | 216 |
| xtensor | 0.25.0 | pkg-config | PASS | 4605 | 945 | 346 |
| tbb | 2021.11.0 | pkg-config | PASS | 30 | 15 | 27 |
| sdl2 | 2.30.0 | pkg-config | PASS | 1997 | 363 | 136 |
| sdl3 | — | — | SKIPPED_MISSING_DEPENDENCY | — | — | — |
| glfw | 3.3.10 | pkg-config | PASS | 145 | 295 | 0 |
| assimp | 5.3.0 | pkg-config | PASS | 23 | 115 | 7 |
| freetype | 26.1.20 | pkg-config | PASS | 351 | 212 | 57 |
| harfbuzz | 8.3.0 | pkg-config | PASS | 824 | 24 | 20 |
| cairo | 1.18.0 | pkg-config | PASS | 628 | 41 | 3 |
| avcodec | 60.31.102 | pkg-config | PASS | 716 | 422 | 0 |
| avformat | 60.16.100 | pkg-config | PASS | 196 | 104 | 1 |
| avutil | 58.29.100 | pkg-config | PASS | 628 | 270 | 57 |
| avfilter | 9.12.100 | pkg-config | PASS | 59 | 18 | 0 |
| swscale | 7.5.100 | pkg-config | PASS | 34 | 36 | 0 |
| swresample | 4.12.100 | pkg-config | PASS | 47 | 7 | 0 |
| openal | 1.23.1 | pkg-config | PASS | 159 | 68 | 0 |
| sndfile | 1.2.2 | pkg-config | PASS | 459 | 108 | 126 |
| imgui | 1.90.1 | pkg-config | PASS | 1117 | 15 | 17 |
| bullet | 3.24 | pkg-config | PASS | 543 | 102 | 18 |
| openssl | 3.0.13 | pkg-config | PASS | 31 | 25 | 16 |
| curl | 8.5.0 | pkg-config | PASS | 1025 | 318 | 18 |
| sqlite3 | 3.45.1 | pkg-config | PASS | 335 | 472 | 0 |
| icu_uc | 74.2 | pkg-config | PASS | 1231 | 134 | 22 |
| icu_i18n | 74.2 | pkg-config | PASS | 1688 | 138 | 22 |
| leptonica | 1.82.0 | pkg-config | PASS | 3268 | 51 | 37 |
| tesseract | 5.3.4 | pkg-config | PASS | 283 | 9 | 0 |
| opencv4 | 4.6.0 | pkg-config | FAIL_INTEROPERABILITY | 2378 | 202 | 139 |
| cpprequests | 0.1.0 | pkg-config | PASS | 162 | 8 | 0 |
| xlnt | 1.6.1 | pkg-config | PASS | 124 | 17 | 25 |
| pangocairo | 1.52.1 | pkg-config | PASS | 957 | 56 | 130 |
| tiff | 4.5.1 | pkg-config | PASS | 283 | 680 | 82 |
| ffmpeg_combined | 58.29.100, 60.16.100, 60.31.102 | pkg-config | PASS | 1540 | 796 | 58 |
| fmt_spdlog | 1.12.0, 9.1.0 | pkg-config | PASS | 153 | 41 | 50 |
| graphics_combined | 0.9.9.8, 1.3.275, 3.3.10 | pkg-config | PASS | 7585 | 1494 | 14 |
| icu_combined | 74.2 | pkg-config | PASS | 2919 | 272 | 44 |
| pcre2_combined | 10.42 | pkg-config | PASS | 837 | 1161 | 9 |
| opencv4_no_static | 4.6.0 | pkg-config | PASS | 2378 | 202 | 139 |
