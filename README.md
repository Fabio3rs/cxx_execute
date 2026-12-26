# cxx_execute

Run C++ source files as scripts on Linux. `cxx_execute` uses GCC or Clang to
compile native executables and caches the results. It can discover C++20
named modules, resolve dependencies through `pkg-config`, and build multiple
translation units incrementally. The companion `cxx_make_module` tool
generates module facades for existing C++ libraries using Clang's AST.

> [!WARNING]
> **Highly experimental software.** This is an early-stage project for
> personal use, research, and education. The CLI, configuration formats,
> cache behavior, and implementation may change without notice. Do not use
> it in production, safety-critical systems, or with important data.
>
> The launcher provides no sandbox. Scripts, dependencies, build tools, and
> CMake projects run with your permissions. Use trusted inputs and run as an
> unprivileged user.

Developed with the assistance of LLM-based coding agents, including Claude
and Codex.

## Build and install

You need Linux, a C++23 compiler, CMake 3.20 or later, and a build tool such as
Ninja or Make. Install `pkg-config` or `pkgconf` for package discovery.

```sh
git clone https://github.com/Fabio3rs/cxx_execute.git
cd cxx_execute
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
cmake --install build --prefix "$HOME/.local"
export PATH="$HOME/.local/bin:$PATH"
```

To try the binaries without installing, run `export PATH="$PWD/build:$PATH"`
from the checkout after building.

## Run a C++ file with a shebang

Save as `hello.cpp`. Put the shebang on the first line.

```cpp
#!/usr/bin/env -S cxx_execute
#include <iostream>

int main(int argc, char** argv) {
    const char* name = argc > 1 ? argv[1] : "world";
    std::cout << "Hello, " << name << "!\n";
}
```

```sh
chmod +x hello.cpp
./hello.cpp "C++ developers"
# Hello, C++ developers!
```

Linux invokes `/usr/bin/env`, which uses `-S` to split the shebang arguments
and locates `cxx_execute` on `PATH`. The launcher compiles the script on the
first run and reuses the executable on subsequent runs while the cache entry
is valid. The program receives the argument after the script path, along with
the usual stdin, stdout, stderr, and exit status. You can also run
`cxx_execute hello.cpp "C++ developers"`, even if the file has no shebang or
execute permission.

## Run C++ from stdin

Use `-` in place of the script path. Arguments after `-` go to the program.

```sh
printf '%s\n' '#include <cstdio>' 'int main() { std::puts("Hello!"); }' | cxx_execute -
```

The launcher reads the source until EOF. The program receives `-` as
`argv[0]` and inherits stdin after the source has been consumed. Quoted
includes and local configuration use the working directory. There is no
per-script configuration. Even with `--cache=exists`, the launcher checks
the source contents before reusing a binary. Use `./-` to run a file named
`-`.

## Import a local C++20 module

Use GCC 14 or later, or Clang with a matching `clang-scan-deps`. In this
example, create both files in the same directory.

**`arithmetic.cppm`**

```cpp
export module arithmetic;

export constexpr int multiply(int a, int b) {
    return a * b;
}
```

**`multiply.cpp`**

```cpp
#!/usr/bin/env -S cxx_execute --compiler g++-14 --standard c++20
#include <iostream>
import arithmetic;

int main() {
    std::cout << multiply(6, 7) << '\n';
}
```

```sh
chmod +x multiply.cpp
./multiply.cpp
# 42
```

Replace `g++-14` with the name of your module-capable compiler as needed.
The launcher discovers `arithmetic.cppm` from `import arithmetic;` and builds
it before the script. The explicit language standard keeps this example in
C++20. For longer options or scripts shared across machines, use a
[configuration file](docs/configuration.md).

## Import the C++23 standard library

Save this script as `std_hello.cpp`. The selected compiler and library
must support the features it uses, including `std::println`.

```cpp
#!/usr/bin/env -S cxx_execute
import std;

int main() {
    std::println("Hello from C++ modules!");
}
```

```sh
chmod +x std_hello.cpp
./std_hello.cpp
```

The launcher builds the standard-library module on demand and shares it
between scripts with compatible compiler settings. It uses official module
sources where available. Clang with libstdc++ can provision an experimental
`std` using a header unit when the installation lacks official modules.
See [standard-library providers](docs/module-discovery.md#standard-library-modules).

## Import a module from an installed package

[CppRequests](https://github.com/Fabio3rs/cpprequests) provides the
`cpprequests` module when built with `CPPREQUESTS_BUILD_MODULES=ON`. Install
a build compatible with your script's compiler and C++ standard library ABI.
Set `PKG_CONFIG_PATH` if `cpprequests.pc` is under a nonstandard prefix.
Use Clang for the variant that includes nlohmann/json because GCC 14 has
known import failures with it.

Save as `http_get.cpp`. It accepts a URL as its first argument and defaults
to a public test endpoint.

```cpp
#!/usr/bin/env -S cxx_execute --compiler clang++
#include <iostream>
import cpprequests;

int main(int argc, char** argv) {
    const char* url = argc > 1 ? argv[1] : "https://httpbin.org/get";
    HttpRequest client;
    auto response = client.request(HttpMethod::GET, url);
    std::cout << response.text << '\n';
}
```

```sh
cxx_execute --compiler clang++ modules find cpprequests
chmod +x http_get.cpp
./http_get.cpp
```

In an offline environment with a local HTTP server, pass its URL explicitly,
for example `./http_get.cpp http://127.0.0.1:8000/`.

## Generate a module facade for an existing library

With [xlnt](https://github.com/xlnt-community/xlnt) installed under
`/opt/xlnt` for a compatible toolchain, generate and publish a facade to the
local module registry. The generator needs Clang to read the library's AST.

```sh
cxx_make_module /opt/xlnt --compiler=clang++ --std=c++23 --publish
cxx_execute --compiler clang++ modules find xlnt
```

Save as `sheet.cpp` and run it in a directory where it can write
`example.xlsx`.

```cpp
#!/usr/bin/env -S cxx_execute --compiler clang++
import xlnt;

int main() {
    xlnt::workbook wb;
    auto ws = wb.active_sheet();
    ws.cell("A1").value("C++ modules");
    ws.cell("A2").value(42);
    wb.save("example.xlsx");
}
```

```sh
chmod +x sheet.cpp
./sheet.cpp
```

The generated facade stays in the local registry, where module discovery can
find it. For a `pkg-config` C library whose headers are not named after the
package (or to adapt constant/type macros and emit an optional `.inc` macro
header), combine the explicit controls:

```sh
cxx_make_module --package=lept --header=allheaders.h --module=leptonica \
    --macros=constants,types --emit-macro-header --gcc14-unnamed-enums --publish
```

Use `--name=NAME` to override both the published package/artifact name and the
default module name (useful for standalone headers), `--emit-compat-header` for
the full original macro set, and omit `--gcc14-unnamed-enums` if you do not
need GCC 14 compatibility for unnamed unscoped enums. When either `.inc` file
is generated, the companion `.pc` exposes it via `-isystem`.

For source checkouts, generation controls, and supported patterns, see the
[module generation guide](docs/module-generation.md).

## Inspect a run

```sh
cxx_execute modules paths
cxx_execute modules capabilities
cxx_execute --compiler g++-14 --standard c++20 --verbose --timings --metrics multiply.cpp
cxx_execute cache stats
```

The default `source` cache mode can reuse a binary across changes to
installed packages and system headers. Use `--rebuild` to rebuild immediately
or `--cache=strict` to validate external dependencies on every run.

## Documentation

- [CLI and configuration](docs/configuration.md)
- [Cache, concurrency, and precompiled headers](docs/cache.md)
- [Automatic module discovery](docs/module-discovery.md)
- [Module facade generation](docs/module-generation.md)
- [Build architecture, dependency scanning, and test commands](docs/architecture.md)
- [Benchmark results and reproduction](benchmarks/RESULTS.md)

Conan integration and automatic invocation of the facade generator by the
main launcher are future work.

## License

[MIT](LICENSE). Vendored [PicoSHA2](third_party/picosha2/LICENSE) retains its
own license.
