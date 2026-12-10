#pragma once
// Namespace-scope declarations of a translation unit, read from Clang's
// JSON AST dump (clang -fsyntax-only -Xclang -ast-dump=json). The dump of a
// library header is large (hundreds of MB once the standard library is
// included) and deeply nested, so it is read as a stream: only declarations
// at namespace scope are materialized, everything else is skipped while the
// dumper's location state is followed.
//
// Clang's JSONNodeDumper writes a location's "file" and "line" only when
// they differ from the previous location it wrote, in document order, nested
// nodes included ("includedFrom" names the includer and is not part of that
// state). Every location in the dump is therefore observed, also inside
// skipped subtrees.
#include "cxx_execute.hpp"
#include <functional>

namespace cxx::ast {

struct Declaration {
    std::string id, kind, name;
    std::string file; // as the compiler spelled it
    long line = 0;
    // Enclosing namespaces, outermost first; "" is an anonymous namespace.
    Strings scope;
    std::vector<bool> inline_scope; // per scope entry
    // extern "C" / extern "C++" blocks around the declaration ("C", "C++").
    std::string language;
    std::string storage;   // storageClass: static, extern...
    std::string type;      // type.qualType
    std::string target;    // UsingShadowDecl: id of the declaration named
    std::string nominated; // UsingDirectiveDecl: id of the namespace
    // Their unqualified names (what is left when the declaration itself is
    // not in the dump, e.g. it comes from a precompiled header).
    std::string target_name, nominated_name;
    Strings enumerators;   // EnumDecl
    bool implicit = false;
    bool complete_definition = false; // records and enums with a body
    bool inline_specified = false;    // inline variables and functions
    bool constexpr_specified = false;
    bool scoped_enum = false;
    bool inline_namespace = false; // NamespaceDecl
    // Declared in a namespace but belonging to a class or another
    // namespace (out-of-line member definitions, qualified declarations).
    bool out_of_line = false;
    // Inside an export declaration (`export { }`, `export namespace`...).
    bool exported = false;
};

struct Dump {
    // Namespace-scope declarations in document order, namespaces included
    // (NamespaceDecl entries carry their own scope, not their members').
    std::vector<Declaration> declarations;
    std::uint64_t bytes = 0;
    std::size_t max_depth = 0;
};

// Pulls the dump's bytes: returns false at the end. A chunk stays valid
// until the next call.
using ByteSource = std::function<bool(std::string_view &chunk)>;

// Throws Error on malformed input. Several concatenated top-level objects
// are accepted (the form -ast-dump-filter produces).
Dump read_dump(const ByteSource &source);
Dump read_dump(std::string_view text);

struct DumpRequest {
    Strings command; // compiler driver and the consumer's compile flags
    fs::path source; // translation unit including the headers
    fs::path scratch;
    // Optional -ast-dump-filter (qualified-name substring).
    std::string filter;
};

struct DumpResult {
    Dump dump;
    Result process; // exit code and stderr; output is not kept
    double milliseconds = 0;
};

// Runs the compiler with -fsyntax-only -Xclang -skip-function-bodies and
// the JSON dump, reading stdout while the compiler writes it (stderr
// separately). Function bodies are not needed to name declarations;
// Clang keeps the bodies that deduce return types.
DumpResult dump_translation_unit(const DumpRequest &request);

} // namespace cxx::ast
