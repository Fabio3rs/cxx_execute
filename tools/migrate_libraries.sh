#!/usr/bin/env bash
# Inventory installed libraries and generate facades for missing modules.
set -euo pipefail

usage() {
    cat <<'HELP'
Usage: tools/migrate_libraries.sh [options]
  --plan              List candidates without generating
  --publish           Publish validated facades into the current registry
  --output DIR        Keep generated packages and logs here (default: mktemp)
  --only NAME         Select a module or pkg-config package (repeatable)
  --prefix DIR        Search an additional installed prefix (repeatable)
  --all-pkg-config    Also try installed .pc packages outside the catalog
  --compiler DRIVER   Select the Clang AST compiler (default: clang++)
  --generator PATH    Select cxx_make_module (default: from PATH)
  --launcher PATH     Select cxx_execute (default: from PATH)
  --help
HELP
}

generator=cxx_make_module
launcher=cxx_execute
compiler=clang++
output=
plan=false
publish=false
all_pc=false
only=()
prefixes=()
while (($#)); do
    case $1 in
        --help) usage; exit 0 ;;
        --plan) plan=true ;;
        --publish) publish=true ;;
        --all-pkg-config) all_pc=true ;;
        --output|--only|--prefix|--compiler|--generator|--launcher)
            if (($# < 2)); then
                printf 'Missing argument for %s\n' "$1" >&2
                exit 2
            fi
            case $1 in
                --output) output=$2 ;;
                --only) only+=("$2") ;;
                --prefix) prefixes+=("$2") ;;
                --compiler) compiler=$2 ;;
                --generator) generator=$2 ;;
                --launcher) launcher=$2 ;;
            esac
            shift ;;
        *) printf 'Unknown option: %s\n' "$1" >&2; exit 2 ;;
    esac
    shift
done

for tool in "$generator" "$launcher" "$compiler" pkg-config jq; do
    if ! command -v "$tool" >/dev/null; then
        printf 'Executable not found: %s\n' "$tool" >&2
        exit 2
    fi
done
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
output=${output:-$(mktemp -d "${TMPDIR:-/tmp}/cxx-library-migration.XXXXXX")}
mkdir -p -- "$output/logs"
output=$(cd -- "$output" && pwd -P)
run=$(mktemp -d "$output/logs/run.XXXXXX")
registry=${XDG_DATA_HOME:-"$HOME/.local/share"}/cxx_execute/packages
arch=$("$compiler" -dumpmachine)
export LC_ALL=C XDG_CACHE_HOME="$run/cache"
pc_paths=()
include_paths=()
cmake_paths=()
for prefix in "${prefixes[@]}" "$HOME/.local"; do
    prefix=$(realpath -m -- "$prefix")
    cmake_paths+=("$prefix")
    for directory in lib/pkgconfig "lib/$arch/pkgconfig" lib64/pkgconfig share/pkgconfig; do
        if [[ -d $prefix/$directory ]]; then pc_paths+=("$prefix/$directory"); fi
    done
    if [[ -d $prefix/include ]]; then include_paths+=("$prefix/include"); fi
done
if (("${#pc_paths[@]}")); then
    pc_path=$(IFS=:; printf '%s' "${pc_paths[*]}")
    export PKG_CONFIG_PATH="$pc_path${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
fi
cmake_path=$(IFS=:; printf '%s' "${cmake_paths[*]}")
export CMAKE_PREFIX_PATH="$cmake_path${CMAKE_PREFIX_PATH:+:$CMAKE_PREFIX_PATH}"
"$compiler" -E -v -x c++ /dev/null >"$run/compiler.out" 2>"$run/compiler.log"
mapfile -t compiler_includes < <(awk '
    /#include <.*> search starts here:/ { active = 1; next }
    /End of search list/ { active = 0 }
    active { sub(/^ +/, ""); print }
' "$run/compiler.log")
include_paths+=("${compiler_includes[@]}")

"$launcher" --cache-dir "$run/launcher-cache" --compiler "$compiler" \
    --format=json modules list >"$run/modules.json" 2>"$run/modules.log" || {
    cat "$run/modules.log" >&2
    exit 2
}
jq -e 'type == "array"' "$run/modules.json" >/dev/null
pkg-config --list-all | sort >"$run/pkg-config.txt"
printf 'module\tpackage\tstatus\tdetail\n' >"$run/report.tsv"
printf 'Output: %s\nReport: %s\n' "$output" "$run/report.tsv"

declare -A catalog_packages=() catalog_modules=() seen=() selected=()
failures=0
report() {
    printf '%s\t%s\t%s\t%s\n' "$1" "$2" "$3" "$4" >>"$run/report.tsv"
    printf '%-25s %-20s %s\n' "$1" "$3" "$4"
}

migrate() {
    local name=$1 package=$2 header=$3 fallback=$4 dev=$5
    local candidate directory physical='' method='' width log="$run/$1.log"
    local -a source=() flags=() words=() roots=()
    if (("${#only[@]}")); then
        for candidate in "${only[@]}"; do
            if [[ $candidate == "$name" || $candidate == "$package" ]]; then
                selected[$candidate]=1
            fi
        done
        if [[ ! ${selected[$name]+yes} && ( -z $package || ! ${selected[$package]+yes} ) ]]; then
            return
        fi
    fi
    if [[ ${seen[$name]+yes} ]]; then
        report "$name" "$package" NAME_COLLISION "another recipe uses this name"
        return
    fi
    seen[$name]=1
    if jq -e --arg name "$name" 'any(.[]; .name == $name)' "$run/modules.json" >/dev/null; then
        report "$name" "$package" ALREADY_MIGRATED "visible to cxx_execute"
        return
    fi
    if [[ -e $registry/$name || -L $registry/$name ]]; then
        report "$name" "$package" REGISTRY_PRESENT "$registry/$name"
        return
    fi
    if [[ -n $package ]] && pkg-config --exists -- "$package"; then
        if [[ -n $(pkg-config --variable=cxx_modules -- "$package") ||
              -n $(pkg-config --variable=cxx_modules_manifest -- "$package") ]]; then
            report "$name" "$package" ALREADY_MIGRATED "modules advertised by pkg-config"
            return
        fi
        source=("--package=$package")
        method=pkg-config
    elif [[ -n $header ]]; then
        case $name in
            nlohmann_json) source=(--cmake-package=nlohmann_json --cmake-target=nlohmann_json::nlohmann_json) ;;
            xlnt) source=(--cmake-package=Xlnt --cmake-target=xlnt::xlnt) ;;
        esac
        if (("${#source[@]}")) && "$generator" "${source[@]}" --inspect >"$run/$name.inspect.json" 2>"$run/$name.inspect.log"; then
            method=CMake
        else
            source=()
            read -r -a words <<< "$fallback"
            roots=("${include_paths[@]}")
            for candidate in "${words[@]}"; do
                if [[ $candidate == -I?* ]]; then roots=("${candidate#-I}" "${roots[@]}"); fi
            done
            for directory in "${roots[@]}"; do
                if [[ -f $directory/$header ]]; then
                    physical=$directory/$header
                    break
                fi
            done
            if [[ -n $physical ]]; then
                source=("$physical" "--cflag=-I${physical%"/$header"}")
                # Keep the discovered header spelling and its include root.
                header=$physical
                for candidate in "${words[@]}"; do
                    case $candidate in
                        -l*|-L*|-Wl,*) source+=("--lib=$candidate") ;;
                        *) source+=("--cflag=$candidate") ;;
                    esac
                done
                method=header
            fi
        fi
    fi
    if [[ -z $method ]]; then
        report "$name" "$package" UNAVAILABLE "${dev:-development headers or metadata missing}"
        return
    fi
    if [[ -e $output/packages/$name/generation.json ]] && ! $publish; then
        report "$name" "$package" ALREADY_GENERATED "$output/packages/$name"
        return
    fi
    if $plan; then
        report "$name" "$package" AVAILABLE "$method"
        return
    fi

    flags=("--compiler=$compiler" --std=c++23 "--name=$name" "--module=$name"
           "--macros=constants,types" --emit-macro-header --emit-compat-header)
    case $name in
        pcre2|pcre2_8b) width=8 ;;
        pcre2_16b) width=16 ;;
        pcre2_32b) width=32 ;;
        pcre2_explicit) width=0; flags+=(--lib=-lpcre2-16 --lib=-lpcre2-32) ;;
        *) width= ;;
    esac
    if [[ -n $width ]]; then flags+=("--prelude=#define PCRE2_CODE_UNIT_WIDTH $width"); fi
    case $name in
        jpeg) flags+=('--prelude=#include <cstddef>' '--prelude=#include <cstdio>') ;;
        glfw) flags+=('--prelude=#define GLFW_INCLUDE_NONE') ;;
        leptonica) flags+=(--gcc14-unnamed-enums) ;;
        tbb) flags+=(--export-public-usings) ;;
        icu_uc) flags+=(--macro-prefix=U_) ;;
        icu_i18n) flags+=(--macro-prefix=U_ --macro-prefix=UCOL_) ;;
        avcodec|avformat|avutil|avfilter|swscale|swresample)
            if [[ $name == avfilter ]]; then
                flags+=('--prelude=#include <cstdint>' '--prelude=#define __STDC_CONSTANT_MACROS')
            fi
            # Include once with C linkage. The direct include then identifies
            # ownership and is suppressed by the library's include guard.
            flags+=('--prelude=extern "C" {' "--prelude=#include <$header>" '--prelude=}') ;;
    esac
    if [[ -n $header ]]; then flags+=("--header=$header"); fi
    # Keep each attempt separate so a retry cannot overwrite earlier artifacts.
    local destination="$output/packages/$name"
    if [[ -e $destination ]]; then destination="$run/$name"; fi
    flags+=("--output=$destination")
    if $publish; then flags+=(--publish); fi
    if "$generator" "${source[@]}" "${flags[@]}" >"$log" 2>&1; then
        if $publish; then
            report "$name" "$package" PUBLISHED "$log"
        else
            report "$name" "$package" GENERATED "$log"
        fi
    else
        report "$name" "$package" FAILED "$log"
        failures=$((failures + 1))
    fi
}

# A tab is shell whitespace, so use a separator that keeps empty fields.
while IFS='|' read -r name package header fallback dev; do
    catalog_modules[$name]=1
    if [[ -n $package ]]; then catalog_packages[$package]=1; fi
    migrate "$name" "$package" "$header" "$fallback" "$dev"
done < <(awk -F '\t' '!/^#/ && $2 != "opencv4_no_static" { OFS="|"; print $2,$4,$5,$6,$3 }' \
             "$repo/tests/library_matrix/catalog.tsv")

if $all_pc || (("${#only[@]}")); then
    while read -r package _; do
        if [[ ! $package =~ ^[[:alnum:]][[:alnum:]_.+-]*$ ||
              ${catalog_packages[$package]+yes} || ${catalog_modules[$package]+yes} ||
              $package == *-modules ]]; then
            continue
        fi
        # These installed headers fail even in traditional C++ consumers.
        case ${package,,} in rapidjson|simdjson) continue ;; esac
        name=${package//[^a-zA-Z0-9_]/_}
        if [[ $name == [0-9]* ]]; then name=lib_$name; fi
        case $name in std|std[0-9]*) continue ;; esac
        migrate "$name" "$package" "" "" ""
    done <"$run/pkg-config.txt"
fi
for candidate in "${only[@]}"; do
    if [[ ! ${selected[$candidate]+yes} ]]; then
        report "$candidate" "" UNKNOWN "not in the catalog or installed pkg-config index"
        failures=$((failures + 1))
    fi
done
((failures == 0))
