#!/bin/sh
set -eu
umask 022

launcher=$1
compiler=${CXX_EXECUTE_TEST_CLANG:-$2}
gcc_root=${CXX_EXECUTE_TEST_GCC_ROOT:-}
unset LD_LIBRARY_PATH LD_PRELOAD LD_AUDIT CXXFLAGS CPPFLAGS LDFLAGS LDLIBS
export PATH="$(dirname "$launcher"):$PATH" CXX="$compiler"

check() {
    if ! grep -F -- "$1" "$2" >/dev/null; then
        cat "$2" >&2
        echo "Missing '$1' in $2" >&2
        exit 1
    fi
}

printf '#!/usr/bin/env -S cxx_execute\nint main() {}\n' > plain.cpp
chmod +x plain.cpp
./plain.cpp
if ! "$compiler" --version | grep -qi clang; then
    echo 'Clang standard library providers require a Clang CMake compiler or CXX_EXECUTE_TEST_CLANG'
    exit 0
fi

mkdir fallback
cd fallback
export XDG_CACHE_HOME="$PWD/cache"
cat > hello.cpp <<'SRC'
#!/usr/bin/env -S cxx_execute --verbose --timings
import std;
int main() { std::println("Hello world!"); }
SRC
cp hello.cpp another.cpp
chmod +x hello.cpp another.cpp
manifest=$("$compiler" -print-library-module-manifest-path 2>/dev/null || :)
if [ "$manifest" = '<NOT PRESENT>' ]; then
    ./hello.cpp >cold.out 2>cold.log || { cat cold.log >&2; exit 1; }
    check 'Hello world!' cold.out
    check 'Std module provider: generated-header-unit' cold.log
    check 'Header unit: cache MISS' cold.log
    ./another.cpp >other.out 2>other.log
    check 'Hello world!' other.out
    check 'Header unit: cache HIT' other.log
    check 'Object cache: HIT generated std.cppm' other.log
    sed -i 's/Hello world!/Hello again!/' hello.cpp
    ./hello.cpp >edit.out 2>edit.log
    check 'Hello again!' edit.out
    check 'Object cache: HIT generated std.cppm' edit.log
    ./hello.cpp >warm.out 2>warm.log
    check 'Hello again!' warm.out
    check 'Binary cache: HIT' warm.log
    cat > adapter.cppm <<'SRC'
export module adapter;
import std;
export void greet() { std::println("Transitive!"); }
SRC
    cat > third.cpp <<'SRC'
#!/usr/bin/env -S cxx_execute --verbose
import adapter;
int main() { greet(); }
SRC
    chmod +x third.cpp
    ./third.cpp >third.out 2>third.log
    check 'Transitive!' third.out
    check 'Object cache: HIT generated std.cppm' third.log

    # Binary receipts can remain valid after an intermediate is corrupted.
    # An independent consumer must rebuild the header unit when it needs it.
    artifacts="$XDG_CACHE_HOME/cxx_execute/artifacts"
    entry=$(find "$artifacts/metadata" -name 'header-unit-*' -type f)
    identity=${entry##*/header-unit-}
    header_unit=$(find "$artifacts/modules" -name "$identity-*.bmi" -type f)
    printf 'damaged PCM\n' > "$header_unit"
    cp another.cpp recovery.cpp
    ./recovery.cpp >recovery.out 2>recovery.log
    check 'Hello world!' recovery.out
    check 'Header unit: cache MISS' recovery.log

    sed '1c#!/usr/bin/env -S cxx_execute' another.cpp > quiet.cpp
    chmod +x quiet.cpp
    ./quiet.cpp >quiet.out 2>quiet.log
    check 'Hello world!' quiet.out
    test ! -s quiet.log
else
    echo "Default Clang fallback fixture requires <NOT PRESENT>, got '${manifest}'"
fi
cd ..

if [ -z "$gcc_root" ]; then
    echo 'Private and relocated GCC fixtures require CXX_EXECUTE_TEST_GCC_ROOT'
    exit 0
fi
gcc_driver="$gcc_root/bin/g++"
installation=$("$gcc_driver" -print-file-name=libstdc++.modules.json)
suffix=$(realpath "$(dirname "$installation")")
suffix=${suffix#"$(realpath "$gcc_root")"/}
triple=$(basename "$(dirname "$suffix")")
version=$(basename "$suffix")
mkdir fixtures
cd fixtures
export XDG_CACHE_HOME="$PWD/cache"

for root in relative absolute; do
    mkdir "$root"
    cp -a "$gcc_root/include" "$gcc_root/lib" "$root/"
done
for root in relative absolute; do
    if [ "$root" = relative ]; then
        headers="../../../../include/c++/$version"
    else
        headers="/usr/include/c++/$version"
    fi
    rm -f "$root/$suffix/libstdc++.modules.json"
    cat > "$root/$suffix/libstdc++.modules.json" <<JSON
{"version":1,"modules":[
 {"logical-name":"std","source-path":"$headers/bits/std.cc","is-std-library":true},
 {"logical-name":"std.compat","source-path":"$headers/bits/std.compat.cc","is-std-library":true}
]}
JSON
done

cat > main.cpp <<'SRC'
import std;
int main() {
    std::println("Hello private!");
    std::println("{}", std::filesystem::read_symlink("/proc/self/exe").string());
}
SRC
cp main.cpp other.cpp
launch() {
    "$launcher" --compiler "$compiler" --cxxflag=-stdlib=libstdc++ --verbose "$@"
}
selected="--cxxflag=--gcc-install-dir=relative/$suffix"
launch "$selected" main.cpp >relative.out 2>relative.log || { cat relative.log >&2; exit 1; }
check 'Hello private!' relative.out
check 'Building module ' relative.log
check 'Binary cache: MISS' relative.log
launch "$selected" other.cpp >other.out 2>other.log
check "Object cache: HIT $PWD/relative/include" other.log
launch "$selected" main.cpp >relative.out 2>warm.log
check 'Binary cache: HIT' warm.log

launch "--cxxflag=--gcc-toolchain=$PWD/absolute" main.cpp >absolute.out 2>absolute.log ||
    { cat absolute.log >&2; exit 1; }
check 'Hello private!' absolute.out
check "Building module $PWD/absolute/include/c++/$version/bits/std.cc" absolute.log
check 'Binary cache: MISS' absolute.log
for root in relative absolute; do
    binary=$(sed -n '2p' "$root.out")
    readelf -d "$binary" >"$root.elf"
    check 'libstdc++.so.6' "$root.elf"
    check "$PWD/$root/lib/$triple" "$root.elf"
    ldd "$binary" >"$root.loader"
    check "libstdc++.so.6 => $PWD/$root/lib/$triple/libstdc++.so.6" "$root.loader"
done

if launch "--cxxflag=--gcc-toolchain=$PWD/absolute" "--ldflag=-L$PWD/relative/$suffix" main.cpp >mixed.out 2>mixed.log; then
    echo 'A library search flag mixed two GCC installations' >&2
    exit 1
fi
check 'but the linker selects' mixed.log

# The same spelling and invocation directory can select a different GCC
# when the prefix link is retargeted.
ln -s relative active
launch --cxxflag=--gcc-install-dir "--cxxflag=active/$suffix" main.cpp >alias.out 2>alias.log
check "Building module " alias.log
check "bits/std.cc" alias.log
ln -sfn absolute active
launch --cxxflag=--gcc-install-dir "--cxxflag=active/$suffix" main.cpp >alias.out 2>alias.log
check 'Binary cache: MISS' alias.log
ldd "$(sed -n '2p' alias.out)" >alias.loader
check "libstdc++.so.6 => $PWD/absolute/lib/$triple/libstdc++.so.6" alias.loader

# Installed sources can provide std even without the metadata file.
mv "relative/$suffix/libstdc++.modules.json" "relative/$suffix/manifest.saved"
launch "$selected" main.cpp >source.out 2>source.log
check 'Std module provider: installed sources' source.log
check 'Hello private!' source.out

# The relocated candidate must exist inside the selected installation.
mv "absolute/include/c++/$version/bits/std.cc" "absolute/include/c++/$version/bits/std.saved"
if launch "--cxxflag=--gcc-toolchain=$PWD/absolute" main.cpp >missing.out 2>missing.log; then
    echo 'Missing relocated source accepted' >&2
    exit 1
fi
check "/usr/include/c++/$version/bits/std.cc" missing.log
check "identified prefix: $PWD/absolute" missing.log
check "local candidate: $PWD/absolute/include/c++/$version/bits/std.cc" missing.log
ln -s "$PWD/relative/include/c++/$version/bits/std.cc" "absolute/include/c++/$version/bits/std.cc"
if launch "--cxxflag=--gcc-toolchain=$PWD/absolute" main.cpp >escape.out 2>escape.log; then
    echo 'Relocated source escaping its prefix accepted' >&2
    exit 1
fi
check 'cannot resolve trusted manifest path' escape.log

cat >native.cpp <<'SRC'
import std;
int main() { return std::puts("GCC native std") < 0; }
SRC
"$launcher" --compiler "$gcc_driver" --verbose native.cpp >native.out 2>native.log ||
    { cat native.log >&2; exit 1; }
check 'GCC native std' native.out
check 'Std module provider: official manifest' native.log
"$launcher" --compiler "$gcc_driver" --verbose native.cpp >native.out 2>native-warm.log
check 'Binary cache: HIT' native-warm.log
