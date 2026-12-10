#!/bin/sh
# Builds the private prefixes tests/module_real_libraries.cpp consumes, from
# local checkouts, and prints the environment to export. Nothing is
# downloaded or installed outside OUT.
#
#   tools/real_library_prefixes.sh OUT CPPREQUESTS_SRC [DOTENV_SRC]
#
# Environment: CLANG (default clang++, with libc++ module sources for the
# libc++ variant), GCC (default g++-14). cpp-httplib needs no build: set
# CXX_EXECUTE_HTTPLIB_SOURCE to a checkout.
set -eu
[ $# -ge 2 ] || { sed -n '2,10p' "$0"; exit 2; }
out=$(realpath -m "$1"); cpprequests=$(realpath "$2"); dotenv=${3:-}
clang=${CLANG:-clang++}; gcc=${GCC:-g++-14}
mkdir -p "$out"

common="-G Ninja -DCMAKE_BUILD_TYPE=Release -DCPPREQUESTS_BUILD_TESTS=OFF
 -DCPPREQUESTS_ENABLE_SANITIZERS=OFF -DCPPREQUESTS_BUILD_EXAMPLES=OFF
 -DCPPREQUESTS_BUILD_MODULES=ON -DCPPREQUESTS_INSTALL=ON"

build() { # name source extra-cmake-args...
    name=$1; src=$2; shift 2
    echo "== $name" >&2
    # shellcheck disable=SC2086
    cmake -S "$src" -B "$out/build-$name" $common \
        -DCMAKE_INSTALL_PREFIX="$out/$name" "$@" >"$out/$name.log" 2>&1
    cmake --build "$out/build-$name" >>"$out/$name.log" 2>&1
    cmake --install "$out/build-$name" >>"$out/$name.log" 2>&1
}

# Clang + libstdc++, POCO and nlohmann/json: cpprequests, cpprequests.poco.
build cpprequests "$cpprequests" -DCMAKE_CXX_COMPILER="$clang" \
    -DCPPREQUESTS_ENABLE_POCO=ON
# GCC 14: JSON off (GCC 14 importers hit an ICE with nlohmann/json in the
# interface's global module fragment; see cpprequests docs/modules.md).
build cpprequests-gcc "$cpprequests" -DCMAKE_CXX_COMPILER="$gcc" \
    -DCPPREQUESTS_ENABLE_POCO=OFF -DCPPREQUESTS_ENABLE_JSON=OFF
# Clang + libc++ (for import std): libc++ and libstdc++ do not mix.
build cpprequests-libcxx "$cpprequests" -DCMAKE_CXX_COMPILER="$clang" \
    -DCMAKE_CXX_FLAGS=-stdlib=libc++ -DCMAKE_EXE_LINKER_FLAGS=-stdlib=libc++ \
    -DCPPREQUESTS_ENABLE_POCO=OFF

echo "export CXX_EXECUTE_REAL_CLANG=$(command -v "$clang")"
echo "export CXX_EXECUTE_CPPREQUESTS_PREFIX=$out/cpprequests"
echo "export CXX_EXECUTE_CPPREQUESTS_GCC_PREFIX=$out/cpprequests-gcc"
echo "export CXX_EXECUTE_CPPREQUESTS_LIBCXX_PREFIX=$out/cpprequests-libcxx"

if [ -n "$dotenv" ]; then
    # dotenv-cpp: a plain CMake install (no module metadata), sanitizers
    # off (its default for a top-level build turns them on).
    echo "== dotenv" >&2
    cmake -S "$(realpath "$dotenv")" -B "$out/build-dotenv" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER="$gcc" \
        -DDOTENV_ENABLE_TESTS=OFF -DDOTENV_ENABLE_SANITIZERS=OFF \
        -DDOTENV_BUILD_EXE=OFF -DCMAKE_INSTALL_PREFIX="$out/dotenv" \
        >"$out/dotenv.log" 2>&1
    cmake --build "$out/build-dotenv" >>"$out/dotenv.log" 2>&1
    cmake --install "$out/build-dotenv" >>"$out/dotenv.log" 2>&1
    echo "export CXX_EXECUTE_DOTENV_PREFIX=$out/dotenv"
fi
