#pragma once
// A named module facade over existing headers: the headers are included in
// the global module fragment, so every declaration stays attached to the
// global module, and the purview re-exports the package's names with
// using-declarations (the strategy libc++ uses for `std`). Header users and
// importers name the same entities: no definition is duplicated, overload
// resolution, templates and ADL behave as with #include, and the library's
// own objects remain the only implementation.
//
// The names come from the compiler's AST (clang_ast.hpp), never from a
// textual parse. What is not exported is recorded with a reason.
#include "clang_ast.hpp"
#include <map>
#include <set>

namespace cxx::facade {

struct Filters {
    // Qualified namespace prefixes ("xlnt", "fx::v1"); when not empty, only
    // names inside one of them are exported.
    Strings namespaces;
    // Qualified namespace prefixes and qualified names never exported.
    Strings exclude;
    // Namespaces treated as implementation details, matched as a suffix of
    // a namespace name, case-insensitively ("detail" covers CurlDetail).
    Strings private_suffixes = {"detail",    "details", "internal",
                                "internals", "impl",    "priv",
                                "private"};
    // Qualified names declared by other packages (or the standard library)
    // to re-export explicitly, e.g. a dependency's type that appears in the
    // package's signatures. Inline namespaces may be omitted.
    Strings export_dependencies;
};

struct Spec {
    std::string module_name;
    // As written after #include, brackets or quotes included.
    Strings headers;
    // Preprocessor lines placed before the includes (e.g. "#undef X").
    Strings prelude;
    // Directories holding the package's headers (absolute).
    Strings roots;
    Filters filters;
    // The dump omits the declarations of a precompiled prefix of external
    // headers (see ast_prefix.hpp): references to them do not resolve.
    bool precompiled_prefix = false;
    // Emit a GCC < 15 workaround for enumerators of unnamed unscoped enums
    // (capture via unary + and re-export in an inline namespace).
    bool gcc14_unnamed_enums = false;
    bool export_public_usings = false;
};

struct Entry {
    std::string name;   // exported name (unqualified)
    std::string target; // qualified name the using-declaration names
    // The declaration finally named (through using-declarations).
    std::string declaration;
    std::string kind; // kind of that declaration
    std::string file;
    long line = 0;
    bool unnamed_enum_enumerator = false;
};

struct Namespace {
    Strings path; // empty: the global namespace
    std::vector<bool> inline_path;
    std::vector<Entry> entries; // sorted by name, unique
};

struct Exclusion {
    std::string name; // qualified
    std::string kind, file;
    long line = 0;
    std::string reason;
};

struct Facade {
    std::string module_name;
    std::vector<Namespace> namespaces; // sorted by path
    std::vector<Exclusion> exclusions; // in declaration order
    // Declarations that need no using-declaration of their own, by
    // category (specializations, deduction guides, out-of-line members...).
    std::map<std::string, std::size_t> covered;
    Strings notes;
    // With precompiled_prefix: references the dump could not resolve that
    // might have changed the result (an exported name or namespace has
    // their name). Empty: the result is the one of the complete dump.
    Strings uncertain;

    std::size_t exported() const;
    // The interface unit (.cppm). `header` is a comment placed first.
    // `after_module_decl`, when non-empty, is inserted right after
    // `export module <name>;` before the namespace export blocks.
    std::string interface_unit(const Spec &spec,
                               std::string_view header = {},
                               std::string_view after_module_decl = {},
                               std::string_view before_module_decl = {}) const;
    // JSON object: exports, exclusions, covered, notes.
    std::string report() const;
};

// owned(file) tells whether a file the dump names belongs to the package;
// by default, whether it lies under one of spec.roots.
Facade build(const ast::Dump &dump, const Spec &spec,
             const std::function<bool(const std::string &)> &owned = {});

// The qualified name of a declaration ("::a::b::name").
std::string qualified(const ast::Declaration &declaration);

// Whether an exported class template needs the GCC < 15 guard: it is
// declared in a namespace other than `path`.
bool gcc14_redeclared(const Strings &path, const Entry &entry);

// Whether `name` is a valid module name (dot-separated identifiers).
// The qualified names ("::ns::name") a facade exports.
std::set<std::string> exported_names(const Facade &facade);

// The names an existing module interface unit exports through
// declarations written in it (export using-declarations and exported
// declarations), from the AST of the interface itself.
std::set<std::string> interface_exports(const ast::Dump &dump,
                                        const fs::path &interface);

bool valid_module_name(std::string_view name);

} // namespace cxx::facade
