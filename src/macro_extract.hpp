#pragma once
// Macro extraction and adaptation for cxx_make_module.
//
// Discovers active macros left defined after preprocessing a library's headers
// (baseline -E -dM plus provenance-preserving -E -dD), classifies them
// preliminarily, probes candidates in batches through Clang's AST JSON dump
// (reusing the precompiled prefix when available), and produces:
//   - capture / #undef / export blocks for the generated .cppm interface;
//   - optional <module>.inc containing preprocessor-only macros and their
//     transitive dependencies within the package;
//   - optional <module>-compat.inc containing original package macros;
//   - a structured JSON report for generation.json.
#include "cxx_execute.hpp"
#include <functional>
#include <map>
#include <set>

namespace cxx::macro {

struct MacroCandidate {
    std::string name;
    std::string replacement;
    std::string origin; // file path as reported by the preprocessor
    unsigned line = 0;

    bool function_like = false;
    bool variadic = false;

    Strings parameters;
    Strings dependencies; // identifier tokens referenced in replacement
};

enum class MacroKind {
    Constant,
    StringLiteral,
    TypeAlias,
    FunctionLike,
    Variadic,
    TokenPasting,
    Stringification,
    ContextDependent,
    Configuration,
    IncludeGuard,
    Unsupported
};

enum class MacroDestination {
    Module,
    MacroHeader,
    CompatibilityHeader,
    Ignored
};

struct MacroAnalysis {
    MacroCandidate candidate;
    MacroKind kind = MacroKind::Unsupported;
    MacroDestination destination = MacroDestination::Ignored;

    std::string qualified_type;
    // For StringLiteral: literal token text from Clang AST (e.g. "\"3.6.0\"")
    // and element type (e.g. "const char").
    std::string literal_value;
    std::string literal_elem_type;

    std::string strategy;   // inline_constexpr, constexpr_char_array, using_alias...
    std::string reason;     // why ignored, routed to .inc, or rejected
    std::string diagnostic; // compiler diagnostic excerpt, when failed

    bool validated = false;
    bool exportable = false;
};

struct Options {
    bool constants = false;
    bool types = false;
    bool emit_macro_header = false;
    bool emit_compat_header = false;
    Strings prefixes; // when non-empty, only matching public names are selected
    Strings exclude;  // macro names excluded from module conversion & public .inc
    std::size_t batch_size = 256;

    bool enabled() const {
        return constants || types || emit_macro_header || emit_compat_header;
    }
};

struct Discovery {
    // Active macros from all sources (used for transitive closure checks).
    std::map<std::string, MacroCandidate> active;
    // Active macros owned by the package, in deterministic order (origin, line, name).
    std::vector<MacroCandidate> owned;
    // Names present in the baseline (-E -dM /dev/null) with identical replacement.
    std::set<std::string> baseline_unchanged;
    double milliseconds = 0;
};

struct ProbeNode {
    std::string kind;
    std::string name;
    std::string qualified_type;
    bool is_invalid = false;
    bool is_constexpr = false;
    bool contains_errors = false;
    bool has_recovery = false;
    bool has_string_literal = false;
    std::string string_literal_value;
    std::string string_literal_type;
};

struct Result {
    std::vector<MacroAnalysis> analyses;
    // Convenience views (references/copies sorted deterministically by name).
    std::vector<MacroAnalysis> module_constants;
    std::vector<MacroAnalysis> module_strings;
    std::vector<MacroAnalysis> module_types;
    std::vector<MacroCandidate> macro_header_defs;
    std::vector<MacroCandidate> compat_header_defs;

    std::size_t discovered = 0;
    std::size_t owned = 0;
    std::size_t probe_invocations = 0;
    double discovery_ms = 0;
    double probe_ms = 0;
    bool used_pch = false;

    std::size_t exported_count() const {
        return module_constants.size() + module_strings.size() +
               module_types.size();
    }
};

struct Request {
    // Compiler invocation prefix: compiler path, -std=..., compile flags.
    Strings discovery_command;
    // Compiler invocation prefix for probing (may include -include-pch flags).
    Strings probe_command;
    bool probe_uses_pch = false;
    // Translation unit content: prelude + #include lines (used for discovery).
    std::string unit_source;
    // Optional translation unit content for probing when probe_uses_pch is true
    // (excludes prelude already present in the PCH). Defaults to unit_source.
    std::string probe_unit_source;
    fs::path scratch;
    Options options;
    // Ownership predicate (same rule as module_facade).
    std::function<bool(const std::string &)> owned;
    // Unqualified names already exported in global scope by the facade.
    std::set<std::string> existing_global_names;
};

// Pure helpers exposed for unit testing.
std::string_view kind_name(MacroKind kind);
std::string_view destination_name(MacroDestination dest);

// Parses the output of `clang -E -dM` into name -> full body (after name).
std::map<std::string, std::string> parse_dm_output(std::string_view text);

// Parses the output of `clang -E -dD`, replaying #line markers, #define, and
// #undef to reconstruct active macros with their final origin and line.
std::map<std::string, MacroCandidate> parse_dd_output(std::string_view text,
                                                      std::string_view unit_name);

// Parses a single #define directive body (text after "#define").
// Returns false if malformed.
bool parse_define_line(std::string_view body, MacroCandidate &out);

// Extracts identifier tokens referenced by replacement (excluding parameters
// and __VA_ARGS__/__VA_OPT__).
Strings extract_dependencies(const MacroCandidate &candidate);

// Preliminary classification without invoking the compiler.
MacroKind classify_preliminary(const MacroCandidate &candidate);

// Parses Clang's filtered -ast-dump=json output for the probe namespace.
// Streaming parser with no fixed nesting depth limit.
std::vector<ProbeNode> parse_probe_ast(std::string_view json_text);

// Computes transitive dependency closure of `roots` within `owned_map`,
// preserving definition order (origin, line, name).
std::vector<MacroCandidate>
transitive_closure(const std::vector<MacroCandidate> &roots,
                   const std::map<std::string, MacroCandidate> &owned_map);

// Full pipeline: discovery -> classification -> AST probing -> closure.
Result extract(const Request &request);

// Generates the .cppm sections: non-exported detail namespace capturing all
// constants/type aliases, #undef lines, and export { ... } block.
std::string module_sections(std::string_view module_name, const Result &result);

// Generates <module>.inc or <module>-compat.inc header content.
std::string format_macro_header(std::string_view module_name,
                                const std::vector<MacroCandidate> &defs,
                                bool compat);

// Formats the JSON value for the "macros" key in generation.json.
std::string report_json(const Result &result, std::string_view module_name);

} // namespace cxx::macro
