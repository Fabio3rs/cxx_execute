// Build: g++-14 -O2 -std=c++23 -Iinclude -Isrc benchmarks/ast_dump_reader.cpp
//        build/libcxx_execute_lib.a -o build/ast_dump_reader
// Run:   clang++ ... -Xclang -ast-dump=json unit.cpp | build/ast_dump_reader
// ROOT... Reads a Clang JSON AST dump from stdin with cxx_make_module's
// streaming reader and prints one JSON line: bytes read, the reader's CPU time
// (its thread's, so waiting for Clang is not counted), and the inventory of the
// package's declarations (namespace scope, in files under the ROOTs) as a
// count and a digest. Two dumps of the same unit, read differently (bodies
// skipped, external headers precompiled), must give the same inventory.
// Used by ast_pch_benchmark.py.
#include "ast_prefix.hpp"
#include "clang_ast.hpp"
#include <algorithm>
#include <cstdio>
#include <ctime>
#include <iostream>
#include <unistd.h>
#include <unordered_map>

namespace {
double thread_cpu_ms() {
    timespec t{};
    ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return static_cast<double>(t.tv_sec) * 1e3 +
           static_cast<double>(t.tv_nsec) / 1e6;
}

std::string join(const cxx::Strings &v, const std::vector<bool> &inline_flags) {
    std::string out;
    for (std::size_t i = 0; i < v.size(); ++i) {
        out += "::";
        if (i < inline_flags.size() && inline_flags[i]) {
            out += "inline ";
        }
        out += v[i];
    }
    return out;
}
} // namespace

int main(int argc, char **argv) {
    cxx::Strings roots;
    for (int i = 1; i < argc; ++i) {
        roots.push_back(cxx::ast::canonical_path(argv[i]));
    }
    std::vector<char> buffer(1 << 20);
    const double begin = thread_cpu_ms();
    cxx::ast::Dump dump;
    try {
        dump = cxx::ast::read_dump([&](std::string_view &chunk) {
            auto n = ::read(0, buffer.data(), buffer.size());
            if (n <= 0) {
                return false;
            }
            chunk =
                std::string_view(buffer.data(), static_cast<std::size_t>(n));
            return true;
        });
    } catch (const std::exception &e) {
        std::cerr << "ast_dump_reader: " << e.what() << "\n";
        return 1;
    }
    const double parse = thread_cpu_ms() - begin;

    std::unordered_map<std::string, bool> owned;
    std::vector<std::string> inventory;
    for (const auto &d : dump.declarations) {
        if (d.file.empty()) {
            continue;
        }
        auto [it, inserted] = owned.try_emplace(d.file, false);
        if (inserted) {
            auto path = cxx::ast::canonical_path(d.file);
            it->second = std::ranges::any_of(
                roots, [&](const auto &r) { return cxx::within(path, r); });
        }
        if (!it->second) {
            continue;
        }
        std::string enumerators;
        for (const auto &e : d.enumerators) {
            enumerators += e + ",";
        }
        // Everything the facade reads, except ids (addresses of one run).
        inventory.push_back(
            d.kind + "|" + join(d.scope, d.inline_scope) + "|" + d.name + "|" +
            cxx::ast::canonical_path(d.file) + ":" + std::to_string(d.line) +
            "|" + d.language + "|" + d.storage + "|" + d.type + "|" +
            d.target_name + "|" + d.nominated_name + "|" + enumerators + "|" +
            std::to_string(d.implicit) + std::to_string(d.complete_definition) +
            std::to_string(d.inline_specified) +
            std::to_string(d.constexpr_specified) +
            std::to_string(d.scoped_enum) + std::to_string(d.inline_namespace) +
            std::to_string(d.out_of_line) + std::to_string(d.exported));
    }
    std::ranges::sort(inventory);
    std::string all;
    for (const auto &line : inventory) {
        all += line + "\n";
    }
    std::cout << "{\"bytes\": " << dump.bytes << ", \"parse_cpu_ms\": " << parse
              << ", \"declarations\": " << dump.declarations.size()
              << ", \"owned\": " << inventory.size() << ", \"digest\": \""
              << cxx::hash(all).substr(0, 16) << "\"}\n";
    if (const char *path = std::getenv("AST_DUMP_READER_INVENTORY")) {
        cxx::atomic_write(path, all);
    }
    return 0;
}
