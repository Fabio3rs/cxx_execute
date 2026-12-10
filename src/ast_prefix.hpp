#pragma once
// Which external headers of a translation unit can be precompiled before its
// AST is dumped. Declarations a PCH provides are not part of Clang's JSON
// dump (-ast-dump does not deserialize them), so a unit that includes a
// package's headers dumps little more than the package's own declarations
// when the standard library and the package's dependencies come from a PCH.
//
// The PCH must not change what the unit means. It holds some of the unit's
// external includes, in their original order and spelling (the "prefix":
// they move before the package's code):
//   - each is included by one of the package's headers (or the unit) at
//     namespace scope (no enclosing braces: not inside a namespace,
//     extern "C" or class), with a plain one-line #include;
//   - it reaches none of the package's headers (they would be precompiled);
//   - no package #pragma (other than diagnostics, once, region, push/pop
//     macro) precedes it (pack, visibility... would apply to it);
//   - and preprocessing proves it: the unit preprocessed with the prefix
//     moved first yields, line by line and file by file, the tokens of the
//     original with only the prefix's lines moved (check_reorder). That is
//     what the parser reads, so macro effects in either direction,
//     __COUNTER__, __INCLUDE_LEVEL__ and __has_include are covered, while
//     headers that are re-read without include guards (libstdc++'s
//     <bits/version.h> pattern) do not stop the prefix by themselves.
// What remains is declaration order: the package's code before an external
// include now sees that header's declarations, which only matters to a
// non-dependent call whose overload set the header extends (in a
// declaration's type; bodies are skipped). --ast-pch=verify compares.
// The prelude (lines before the headers) and forced includes come first in
// both forms and are precompiled with the prefix; a package header reached
// from them makes the optimization unusable.
//
// Nothing here parses C++: the preprocessor's output (-E) gives the
// inclusion order, the brace depth of the active code and the tokens, read
// as a stream.
#include "cxx_execute.hpp"
#include <optional>
#include <set>

namespace cxx::ast {

struct PrefixRequest {
    Strings command; // compiler driver and the flags of the dump
    fs::path source; // the unit: prelude lines, then the headers
    std::size_t prelude_lines = 0;
    Strings roots; // the package's header directories
    fs::path scratch;
};

struct PrefixCandidate {
    std::string directive; // "#include <x>", as the package spelled it
    std::string file;      // canonical path of the header included
    std::string includer;  // canonical path of the file including it
    long line = 0;         // of the directive in the includer
    // Canonical files read first under it (itself included).
    std::vector<std::string> files;
    std::string blocker;        // why it cannot be precompiled; empty: it can
    std::size_t first_line = 0; // index of the unit's next token line
};

// The unit's token lines, each with the file it comes from.
struct TokenLines {
    std::string text; // the lines, '\n'-terminated
    std::vector<std::size_t> begin;
    std::vector<std::uint32_t> file;  // index into files; 0: the unit
    std::vector<std::int32_t> origin; // candidate index, or -1
    Strings files;
    std::size_t size() const { return begin.size(); }
    std::string_view line(std::size_t i) const;
};

struct PrefixAnalysis {
    // External headers included directly by the package (or the unit), in
    // first-inclusion order.
    std::vector<PrefixCandidate> candidates;
    // Files the prelude and forced includes read (always precompiled).
    std::vector<std::string> fixed_files;
    Strings owned_files; // the package's headers the unit reads
    // Every file the unit reads (canonical). A file only probed by
    // __has_include is not one of them.
    std::set<std::string> entered;
    std::string unsafe; // non-empty: no prefix can be used
    TokenLines tokens;
    // Token lines before the first header's (prelude, forced includes).
    std::size_t header_start = 0;
    double milliseconds = 0;
};

PrefixAnalysis analyze_prefix(const PrefixRequest &request);

struct PrefixPlan {
    Strings directives;               // in order
    std::vector<std::size_t> indices; // of the candidates precompiled
    std::set<std::string> files;      // every file the PCH should read
    std::size_t used = 0;             // candidates precompiled
    Strings skipped;                  // candidates left in place, and why
};

// The eligible candidates, in order, reaching none of keep_out (canonical
// files whose declarations must stay in the dump) and not pinned (indices
// a token comparison kept in place). Candidates that cannot move are
// skipped: the ones after them may move.
PrefixPlan plan_prefix(const PrefixAnalysis &analysis,
                       const std::set<std::string> &keep_out,
                       const std::set<std::size_t> &pinned = {});

// The candidates' files whose text names one of `names` (identifiers):
// every file that could declare them, and some that only mention them.
std::set<std::string> files_naming(const PrefixAnalysis &analysis,
                                   const std::set<std::string> &names);

struct ReorderCheck {
    bool equivalent = false;
    // Otherwise, the first difference: in a moved candidate's lines
    // (`candidate`), or in the rest at token line `line`, where one of the
    // candidates moved from after it (`after`, in order) is the cause.
    std::string difference;
    std::optional<std::size_t> candidate;
    std::size_t line = 0;
    std::vector<std::size_t> after;
    // Those of `after` that define or undefine a macro named in the file
    // where the difference is: the likely causes.
    std::vector<std::size_t> suspects;
    double milliseconds = 0;
};

// Preprocesses the unit with the plan's prefix first and compares its token
// lines with the original's, the prefix's lines moved.
ReorderCheck check_reorder(const PrefixRequest &request,
                           const PrefixAnalysis &analysis,
                           const PrefixPlan &plan);

// Canonical form used for every path above.
std::string canonical_path(const std::string &path);

} // namespace cxx::ast
