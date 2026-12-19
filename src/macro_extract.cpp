#include "macro_extract.hpp"
#include "internal.hpp"
#include "json.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <queue>
#include <sstream>
#include <unordered_set>

namespace cxx::macro {
namespace {

using Clock = std::chrono::steady_clock;

bool is_ident_start(char c) {
    return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_';
}

bool is_ident_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

bool is_reserved_identifier(std::string_view name) {
    if (name.find("__") != std::string_view::npos) {
        return true;
    }
    return name.size() >= 2 && name[0] == '_' &&
           std::isupper(static_cast<unsigned char>(name[1])) != 0;
}

bool is_cpp_keyword(std::string_view name) {
    static const std::unordered_set<std::string_view> kKeywords = {
        "alignas",   "alignof",   "and",       "and_eq",   "asm",
        "auto",      "bitand",    "bitor",     "bool",     "break",
        "case",      "catch",     "char",      "char8_t",  "char16_t",
        "char32_t",  "class",     "compl",     "concept",  "const",
        "consteval", "constexpr", "constinit", "const_cast", "continue",
        "co_await",  "co_return", "co_yield",  "decltype", "default",
        "delete",    "do",        "double",    "dynamic_cast", "else",
        "enum",      "explicit",  "export",    "extern",   "false",
        "float",     "for",       "friend",    "goto",     "if",
        "inline",    "int",       "long",      "mutable",  "namespace",
        "new",       "noexcept",  "not",       "not_eq",   "nullptr",
        "operator",  "or",        "or_eq",     "private",  "protected",
        "public",    "register",  "reinterpret_cast", "requires", "return",
        "short",     "signed",    "sizeof",    "static",   "static_assert",
        "static_cast", "struct",  "switch",    "template", "this",
        "thread_local", "throw",  "true",      "try",      "typedef",
        "typeid",    "typename",  "union",     "unsigned", "using",
        "virtual",   "void",      "volatile",  "wchar_t",  "while",
        "xor",       "xor_eq",    "restrict",  "_Alignas", "_Alignof",
        "_Atomic",   "_Bool",     "_Complex",  "_Generic", "_Imaginary",
        "_Noreturn", "_Static_assert", "_Thread_local"};
    return kKeywords.contains(name);
}

std::string_view trim_sv(std::string_view s) {
    while (!s.empty() &&
           (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
        s.remove_prefix(1);
    }
    while (!s.empty() &&
           (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

std::string sanitize_ident(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    for (char c : name) {
        out += is_ident_char(c) ? c : '_';
    }
    if (out.empty() || std::isdigit(static_cast<unsigned char>(out[0])) != 0) {
        out = "m_" + out;
    }
    return out;
}

bool contains_ident(std::string_view text, std::string_view needle) {
    std::size_t i = 0;
    while (i < text.size()) {
        if (text[i] == '"' || text[i] == '\'') {
            char q = text[i++];
            while (i < text.size() && text[i] != q) {
                if (text[i] == '\\' && i + 1 < text.size()) {
                    ++i;
                }
                ++i;
            }
            if (i < text.size()) {
                ++i;
            }
            continue;
        }
        if (is_ident_start(text[i])) {
            std::size_t start = i++;
            while (i < text.size() && is_ident_char(text[i])) {
                ++i;
            }
            if (text.substr(start, i - start) == needle) {
                return true;
            }
            continue;
        }
        ++i;
    }
    return false;
}

bool has_token_pasting(std::string_view replacement) {
    std::size_t i = 0;
    while (i < replacement.size()) {
        char c = replacement[i];
        if (c == '"' || c == '\'') {
            char q = replacement[i++];
            while (i < replacement.size() && replacement[i] != q) {
                if (replacement[i] == '\\' && i + 1 < replacement.size()) {
                    ++i;
                }
                ++i;
            }
            if (i < replacement.size()) {
                ++i;
            }
            continue;
        }
        if (c == '#' && i + 1 < replacement.size() && replacement[i + 1] == '#') {
            return true;
        }
        ++i;
    }
    return false;
}

bool has_stringification(const MacroCandidate &c) {
    if (!c.function_like) {
        return false;
    }
    std::unordered_set<std::string_view> params;
    for (const auto &p : c.parameters) {
        params.insert(p);
    }
    const auto &r = c.replacement;
    std::size_t i = 0;
    while (i < r.size()) {
        char ch = r[i];
        if (ch == '"' || ch == '\'') {
            char q = r[i++];
            while (i < r.size() && r[i] != q) {
                if (r[i] == '\\' && i + 1 < r.size()) {
                    ++i;
                }
                ++i;
            }
            if (i < r.size()) {
                ++i;
            }
            continue;
        }
        if (ch == '#') {
            if (i + 1 < r.size() && r[i + 1] == '#') {
                i += 2;
                continue;
            }
            std::size_t j = i + 1;
            while (j < r.size() && (r[j] == ' ' || r[j] == '\t')) {
                ++j;
            }
            if (j < r.size() && is_ident_start(r[j])) {
                std::size_t start = j++;
                while (j < r.size() && is_ident_char(r[j])) {
                    ++j;
                }
                auto tok = std::string_view(r).substr(start, j - start);
                if (params.contains(tok) || tok == "__VA_ARGS__") {
                    return true;
                }
            }
        }
        ++i;
    }
    return false;
}

bool is_context_dependent(std::string_view replacement) {
    static const std::array<std::string_view, 9> kBuiltins = {
        "__FILE__",     "__LINE__",           "__COUNTER__",
        "__DATE__",     "__TIME__",           "__func__",
        "__FUNCTION__", "__PRETTY_FUNCTION__", "__BASE_FILE__"};
    for (auto b : kBuiltins) {
        if (contains_ident(replacement, b)) {
            return true;
        }
    }
    return false;
}

bool looks_like_include_guard(const MacroCandidate &c) {
    if (c.function_like || !trim_sv(c.replacement).empty()) {
        return false;
    }
    const std::string_view name = c.name;
    for (std::string_view suffix :
         {"_H", "_H_", "_HPP", "_HPP_", "_HH", "_HH_", "_HXX", "_HXX_",
          "_INCLUDED", "_INCLUDED_", "_GUARD", "_GUARD_"}) {
        if (name.ends_with(suffix)) {
            return true;
        }
    }
    if (name.starts_with("HEADER_") || name.starts_with("INCLUDE_") ||
        name.starts_with("GUARD_")) {
        return true;
    }
    if (!c.origin.empty()) {
        std::string stem = fs::path(c.origin).filename().string();
        std::string upper_stem;
        upper_stem.reserve(stem.size());
        for (char ch : stem) {
            upper_stem += std::isalnum(static_cast<unsigned char>(ch)) != 0
                              ? static_cast<char>(
                                    std::toupper(static_cast<unsigned char>(ch)))
                              : '_';
        }
        if (!upper_stem.empty()) {
            std::string upper_name(name);
            for (char &ch : upper_name) {
                ch = static_cast<char>(
                    std::toupper(static_cast<unsigned char>(ch)));
            }
            if (upper_name == upper_stem ||
                upper_name.ends_with("_" + upper_stem) ||
                upper_name.ends_with("_" + upper_stem + "_")) {
                return true;
            }
        }
    }
    return false;
}

bool parse_line_marker(std::string_view line, unsigned &line_no,
                       std::string &file) {
    if (!line.starts_with("# ")) {
        return false;
    }
    std::size_t i = 2;
    if (i >= line.size() ||
        std::isdigit(static_cast<unsigned char>(line[i])) == 0) {
        return false;
    }
    unsigned long n = 0;
    while (i < line.size() &&
           std::isdigit(static_cast<unsigned char>(line[i])) != 0) {
        n = n * 10 + static_cast<unsigned long>(line[i] - '0');
        ++i;
    }
    while (i < line.size() && line[i] == ' ') {
        ++i;
    }
    if (i >= line.size() || line[i] != '"') {
        return false;
    }
    ++i;
    std::string out;
    while (i < line.size() && line[i] != '"') {
        if (line[i] == '\\' && i + 1 < line.size()) {
            char next = line[++i];
            if (next == 'n') {
                out.push_back('\n');
            } else if (next == 't') {
                out.push_back('\t');
            } else {
                out.push_back(next);
            }
        } else {
            out.push_back(line[i]);
        }
        ++i;
    }
    if (i >= line.size()) {
        return false;
    }
    line_no = static_cast<unsigned>(n);
    file = std::move(out);
    return true;
}

bool is_synthetic_file(std::string_view file, std::string_view unit_name) {
    return file.empty() || file == "<built-in>" || file == "<command line>" ||
           file == "<stdin>" || (!unit_name.empty() && file == unit_name);
}

std::string full_define_body(const MacroCandidate &c) {
    std::string out;
    if (c.function_like) {
        out.push_back('(');
        for (std::size_t i = 0; i < c.parameters.size(); ++i) {
            if (i > 0) {
                out += ", ";
            }
            out += c.parameters[i];
        }
        if (c.variadic) {
            if (!c.parameters.empty()) {
                out += ", ";
            }
            out += "...";
        }
        out.push_back(')');
    }
    if (!c.replacement.empty()) {
        out.push_back(' ');
        out += c.replacement;
    }
    return out;
}

std::string format_define_line(const MacroCandidate &c) {
    return "#define " + c.name + full_define_body(c);
}

// Extracts element type from a StringLiteral qualType like "const char[6]".
std::string string_literal_element_type(std::string_view qual_type) {
    auto bracket = qual_type.find('[');
    if (bracket == std::string_view::npos) {
        return {};
    }
    return std::string(trim_sv(qual_type.substr(0, bracket)));
}

bool matches_prefix_filters(const std::string &name, const Options &options) {
    if (std::ranges::find(options.exclude, name) != options.exclude.end()) {
        return false;
    }
    if (options.prefixes.empty()) {
        return true;
    }
    return std::ranges::any_of(options.prefixes, [&](const std::string &p) {
        return name.starts_with(p);
    });
}

// Streaming JSON parser for Clang's filtered probe AST dump.
// No recursion-depth limit on nested AST expressions.
class ProbeJsonParser {
  public:
    explicit ProbeJsonParser(std::string_view text) : text_(text) {}

    std::vector<ProbeNode> parse() {
        std::vector<ProbeNode> nodes;
        skip_ws();
        while (pos_ < text_.size()) {
            if (text_[pos_] == '{') {
                parse_top_object(nodes);
            } else {
                break;
            }
            skip_ws();
        }
        return nodes;
    }

  private:
    std::string_view text_;
    std::size_t pos_ = 0;

    void skip_ws() {
        while (pos_ < text_.size()) {
            char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    std::string read_string() {
        std::string out;
        if (pos_ >= text_.size() || text_[pos_] != '"') {
            return out;
        }
        ++pos_;
        while (pos_ < text_.size()) {
            char c = text_[pos_++];
            if (c == '"') {
                return out;
            }
            if (c == '\\' && pos_ < text_.size()) {
                char e = text_[pos_++];
                switch (e) {
                case '"':
                    out.push_back('"');
                    break;
                case '\\':
                    out.push_back('\\');
                    break;
                case '/':
                    out.push_back('/');
                    break;
                case 'b':
                    out.push_back('\b');
                    break;
                case 'f':
                    out.push_back('\f');
                    break;
                case 'n':
                    out.push_back('\n');
                    break;
                case 'r':
                    out.push_back('\r');
                    break;
                case 't':
                    out.push_back('\t');
                    break;
                case 'u': {
                    if (pos_ + 4 <= text_.size()) {
                        unsigned code = 0;
                        bool ok = true;
                        for (int k = 0; k < 4; ++k) {
                            char h = text_[pos_ + static_cast<std::size_t>(k)];
                            code <<= 4;
                            if (h >= '0' && h <= '9') {
                                code |= static_cast<unsigned>(h - '0');
                            } else if (h >= 'a' && h <= 'f') {
                                code |= static_cast<unsigned>(h - 'a' + 10);
                            } else if (h >= 'A' && h <= 'F') {
                                code |= static_cast<unsigned>(h - 'A' + 10);
                            } else {
                                ok = false;
                                break;
                            }
                        }
                        pos_ += 4;
                        if (ok && code < 0x80) {
                            out.push_back(static_cast<char>(code));
                        } else if (ok && code < 0x800) {
                            out.push_back(static_cast<char>(0xC0 | (code >> 6)));
                            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                        } else if (ok) {
                            out.push_back(static_cast<char>(0xE0 | (code >> 12)));
                            out.push_back(
                                static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                        }
                    }
                    break;
                }
                default:
                    out.push_back(e);
                    break;
                }
            } else {
                out.push_back(c);
            }
        }
        return out;
    }

    bool read_bool() {
        skip_ws();
        if (text_.substr(pos_).starts_with("true")) {
            pos_ += 4;
            return true;
        }
        if (text_.substr(pos_).starts_with("false")) {
            pos_ += 5;
            return false;
        }
        skip_value();
        return false;
    }

    // Iterative skip of any JSON value (unbounded depth).
    void skip_value() {
        skip_ws();
        if (pos_ >= text_.size()) {
            return;
        }
        char c = text_[pos_];
        if (c == '"') {
            (void)read_string();
            return;
        }
        if (c != '{' && c != '[') {
            while (pos_ < text_.size()) {
                char ch = text_[pos_];
                if (ch == ',' || ch == '}' || ch == ']' || ch == ' ' ||
                    ch == '\n' || ch == '\r' || ch == '\t') {
                    break;
                }
                ++pos_;
            }
            return;
        }
        std::vector<char> stack;
        stack.push_back(c == '{' ? '}' : ']');
        ++pos_;
        while (!stack.empty() && pos_ < text_.size()) {
            char ch = text_[pos_++];
            if (ch == '"') {
                while (pos_ < text_.size()) {
                    char sc = text_[pos_++];
                    if (sc == '\\' && pos_ < text_.size()) {
                        ++pos_;
                    } else if (sc == '"') {
                        break;
                    }
                }
            } else if (ch == '{') {
                stack.push_back('}');
            } else if (ch == '[') {
                stack.push_back(']');
            } else if (ch == stack.back()) {
                stack.pop_back();
            }
        }
    }

    std::string read_qual_type() {
        skip_ws();
        if (pos_ >= text_.size() || text_[pos_] != '{') {
            skip_value();
            return {};
        }
        std::string qt;
        ++pos_;
        for (;;) {
            skip_ws();
            if (pos_ >= text_.size()) {
                break;
            }
            if (text_[pos_] == '}') {
                ++pos_;
                break;
            }
            auto key = read_string();
            skip_ws();
            if (pos_ < text_.size() && text_[pos_] == ':') {
                ++pos_;
            }
            skip_ws();
            if (key == "qualType" && pos_ < text_.size() && text_[pos_] == '"') {
                qt = read_string();
            } else {
                skip_value();
            }
            skip_ws();
            if (pos_ < text_.size() && text_[pos_] == ',') {
                ++pos_;
            }
        }
        return qt;
    }

    // Iterative walk over an AST subtree under a VarDecl/TypeAliasDecl.
    // Records containsErrors, RecoveryExpr, and direct StringLiteral.
    void scan_subtree(ProbeNode &target) {
        struct Frame {
            bool is_array = false;
            bool in_inner = false;
            bool is_string_literal = false;
            std::string sl_value;
            std::string sl_type;
            int depth = 0; // wrapper depth from VarDecl's inner
        };
        std::vector<Frame> stack;
        // Called positioned at '[' of "inner".
        skip_ws();
        if (pos_ >= text_.size() || text_[pos_] != '[') {
            skip_value();
            return;
        }
        // Only treat a StringLiteral as the direct initializer value when
        // reached through transparent wrappers (ImplicitCastExpr, ParenExpr,
        // ConstantExpr, ExprWithCleanups) and it's the sole child.
        std::string root_wrapper_kind;
        bool direct_sl_possible = true;
        bool saw_other_at_wrapper = false;

        ++pos_;
        stack.push_back(Frame{true, true, false, {}, {}, 0});
        std::string pending_key;
        bool expect_key = false;
        while (!stack.empty() && pos_ < text_.size()) {
            skip_ws();
            if (pos_ >= text_.size()) {
                break;
            }
            Frame &top = stack.back();
            char ch = text_[pos_];
            if (top.is_array) {
                if (ch == ']') {
                    ++pos_;
                    stack.pop_back();
                    continue;
                }
                if (ch == ',') {
                    ++pos_;
                    continue;
                }
                if (ch == '{') {
                    ++pos_;
                    int next_depth = top.depth + 1;
                    stack.push_back(Frame{false, false, false, {}, {}, next_depth});
                    expect_key = true;
                    continue;
                }
                skip_value();
                continue;
            }
            // Object frame
            if (ch == '}') {
                if (top.is_string_literal && direct_sl_possible &&
                    top.depth <= 3 && !saw_other_at_wrapper) {
                    target.has_string_literal = true;
                    target.string_literal_value = std::move(top.sl_value);
                    target.string_literal_type = std::move(top.sl_type);
                }
                ++pos_;
                stack.pop_back();
                continue;
            }
            if (ch == ',') {
                ++pos_;
                expect_key = true;
                continue;
            }
            if (expect_key) {
                pending_key = read_string();
                skip_ws();
                if (pos_ < text_.size() && text_[pos_] == ':') {
                    ++pos_;
                }
                expect_key = false;
                continue;
            }
            // Read value for pending_key
            skip_ws();
            if (pending_key == "kind" && pos_ < text_.size() &&
                text_[pos_] == '"') {
                std::string k = read_string();
                if (k == "RecoveryExpr") {
                    target.has_recovery = true;
                    direct_sl_possible = false;
                } else if (k == "StringLiteral") {
                    top.is_string_literal = true;
                } else if (k == "ImplicitCastExpr" || k == "ParenExpr" ||
                           k == "ConstantExpr" || k == "ExprWithCleanups") {
                    // Transparent wrapper around potential StringLiteral.
                } else {
                    if (top.depth <= 3) {
                        saw_other_at_wrapper = true;
                        direct_sl_possible = false;
                    }
                }
            } else if (pending_key == "containsErrors") {
                if (read_bool()) {
                    target.contains_errors = true;
                }
            } else if (pending_key == "value" && top.is_string_literal &&
                       pos_ < text_.size() && text_[pos_] == '"') {
                top.sl_value = read_string();
            } else if (pending_key == "type" && top.is_string_literal) {
                top.sl_type = read_qual_type();
            } else if (pending_key == "inner" && pos_ < text_.size() &&
                       text_[pos_] == '[') {
                ++pos_;
                stack.push_back(Frame{true, true, false, {}, {}, top.depth});
            } else {
                skip_value();
            }
            expect_key = true;
        }
        (void)root_wrapper_kind;
    }

    ProbeNode parse_decl_object() {
        ProbeNode node;
        ++pos_; // '{'
        for (;;) {
            skip_ws();
            if (pos_ >= text_.size()) {
                break;
            }
            if (text_[pos_] == '}') {
                ++pos_;
                break;
            }
            auto key = read_string();
            skip_ws();
            if (pos_ < text_.size() && text_[pos_] == ':') {
                ++pos_;
            }
            skip_ws();
            if (key == "kind" && pos_ < text_.size() && text_[pos_] == '"') {
                node.kind = read_string();
            } else if (key == "name" && pos_ < text_.size() &&
                       text_[pos_] == '"') {
                node.name = read_string();
            } else if (key == "type") {
                node.qualified_type = read_qual_type();
            } else if (key == "isInvalid") {
                node.is_invalid = read_bool();
            } else if (key == "constexpr") {
                node.is_constexpr = read_bool();
            } else if (key == "containsErrors") {
                node.contains_errors = read_bool();
            } else if (key == "inner" && pos_ < text_.size() &&
                       text_[pos_] == '[') {
                scan_subtree(node);
            } else {
                skip_value();
            }
            skip_ws();
            if (pos_ < text_.size() && text_[pos_] == ',') {
                ++pos_;
            }
        }
        return node;
    }

    void parse_top_object(std::vector<ProbeNode> &out) {
        ++pos_; // '{'
        for (;;) {
            skip_ws();
            if (pos_ >= text_.size()) {
                break;
            }
            if (text_[pos_] == '}') {
                ++pos_;
                break;
            }
            auto key = read_string();
            skip_ws();
            if (pos_ < text_.size() && text_[pos_] == ':') {
                ++pos_;
            }
            skip_ws();
            if (key == "inner" && pos_ < text_.size() && text_[pos_] == '[') {
                ++pos_;
                for (;;) {
                    skip_ws();
                    if (pos_ >= text_.size()) {
                        break;
                    }
                    if (text_[pos_] == ']') {
                        ++pos_;
                        break;
                    }
                    if (text_[pos_] == '{') {
                        out.push_back(parse_decl_object());
                    } else {
                        skip_value();
                    }
                    skip_ws();
                    if (pos_ < text_.size() && text_[pos_] == ',') {
                        ++pos_;
                    }
                }
            } else {
                skip_value();
            }
            skip_ws();
            if (pos_ < text_.size() && text_[pos_] == ',') {
                ++pos_;
            }
        }
    }
};

// Runs a single Clang AST JSON probe on `source_text`.
struct ProbeRun {
    int code = 0;
    std::vector<ProbeNode> nodes;
    std::string diagnostics;
};

ProbeRun run_probe(const Request &req, const std::string &source_text,
                   const fs::path &probe_file, std::size_t &invocations) {
    atomic_write(probe_file, source_text);
    ProcessSpec spec;
    spec.args = req.probe_command;
    append(spec.args, {"-fsyntax-only", "-Xclang", "-ast-dump=json", "-Xclang",
                       "-ast-dump-filter=cxx_make_module_macro_probe",
                       probe_file.string()});
    spec.scratch = req.scratch;
    spec.merge_output = false;
    ++invocations;
    auto res = process(spec);
    ProbeRun out;
    out.code = res.code;
    out.diagnostics = res.stderr_output;
    if (!res.output.empty()) {
        out.nodes = parse_probe_ast(res.output);
    }
    return out;
}

// Extracts probe line numbers associated with "error:" diagnostics in probe_file.
std::set<std::size_t> error_lines_in_file(std::string_view stderr_text,
                                          std::string_view file_name,
                                          std::map<std::size_t, std::string> &diag_by_line) {
    std::set<std::size_t> lines;
    std::istringstream in{std::string(stderr_text)};
    for (std::string line; std::getline(in, line);) {
        auto pos = line.find(file_name);
        if (pos == std::string::npos) {
            continue;
        }
        auto after = pos + file_name.size();
        if (after >= line.size() || line[after] != ':') {
            continue;
        }
        std::size_t i = after + 1;
        std::size_t line_no = 0;
        while (i < line.size() &&
               std::isdigit(static_cast<unsigned char>(line[i])) != 0) {
            line_no = line_no * 10 + static_cast<std::size_t>(line[i] - '0');
            ++i;
        }
        if (line_no == 0) {
            continue;
        }
        if (line.find(": error:", i) != std::string::npos ||
            line.find(": fatal error:", i) != std::string::npos) {
            lines.insert(line_no);
            if (!diag_by_line.contains(line_no)) {
                diag_by_line.emplace(line_no, line);
            }
        }
    }
    return lines;
}

struct ProbeOutcome {
    bool ok = false;
    ProbeNode node;
    std::string diagnostic;
};

// Probes a batch of indices against `req.unit_source`, returning a verified
// ProbeOutcome per index. Uses diagnostic-guided pruning first, then falls back
// to binary splitting if a batch still fails with unattributed errors.
void probe_batch(const Request &req, const std::vector<MacroAnalysis> &items,
                 const std::vector<std::size_t> &indices, bool type_probe,
                 std::vector<ProbeOutcome> &outcomes,
                 const fs::path &probe_file, std::size_t &invocations) {
    if (indices.empty()) {
        return;
    }
    const std::string tag = type_probe ? "type_" : "macro_";
    const std::string &probe_src =
        req.probe_unit_source.empty() ? req.unit_source : req.probe_unit_source;
    std::string body;
    body.reserve(probe_src.size() + indices.size() * 64 + 128);
    body += probe_src;
    body += "\nnamespace cxx_make_module_macro_probe {\n";
    // Compute starting line number of the first declaration line.
    std::size_t first_decl_line = 1;
    for (char ch : body) {
        if (ch == '\n') {
            ++first_decl_line;
        }
    }
    std::map<std::size_t, std::size_t> line_to_idx;
    std::map<std::string, std::size_t> name_to_idx;
    std::size_t cur_line = first_decl_line;
    for (std::size_t idx : indices) {
        std::string decl_name = tag + std::to_string(idx);
        const auto &mname = items[idx].candidate.name;
        if (type_probe) {
            body += "using " + decl_name + " = " + mname + ";\n";
        } else {
            body += "inline constexpr auto " + decl_name + " = " + mname + ";\n";
        }
        line_to_idx[cur_line] = idx;
        name_to_idx[decl_name] = idx;
        ++cur_line;
    }
    body += "}\n";

    auto run = run_probe(req, body, probe_file, invocations);
    if (run.code == 0) {
        for (const auto &node : run.nodes) {
            auto it = name_to_idx.find(node.name);
            if (it == name_to_idx.end()) {
                continue;
            }
            const bool expected_kind =
                type_probe ? (node.kind == "TypeAliasDecl")
                           : (node.kind == "VarDecl" && node.is_constexpr);
            if (!expected_kind || node.is_invalid || node.contains_errors ||
                node.has_recovery || node.qualified_type.empty() ||
                node.qualified_type == "const auto" ||
                node.qualified_type == "auto") {
                outcomes[it->second].ok = false;
                outcomes[it->second].diagnostic =
                    "invalid AST node (" + node.kind + ": " +
                    node.qualified_type + ")";
                continue;
            }
            outcomes[it->second].ok = true;
            outcomes[it->second].node = node;
        }
        return;
    }

    if (indices.size() == 1) {
        outcomes[indices[0]].ok = false;
        outcomes[indices[0]].diagnostic = trim(run.diagnostics);
        if (outcomes[indices[0]].diagnostic.size() > 400) {
            outcomes[indices[0]].diagnostic.resize(400);
        }
        return;
    }

    // Fast path: eliminate indices explicitly named in Clang's error lines.
    std::map<std::size_t, std::string> diag_by_line;
    auto err_lines =
        error_lines_in_file(run.diagnostics, probe_file.string(), diag_by_line);
    std::set<std::size_t> bad_indices;
    for (std::size_t l : err_lines) {
        auto it = line_to_idx.find(l);
        if (it != line_to_idx.end()) {
            bad_indices.insert(it->second);
            outcomes[it->second].ok = false;
            outcomes[it->second].diagnostic = diag_by_line[l];
        }
    }
    if (!bad_indices.empty() && bad_indices.size() < indices.size()) {
        std::vector<std::size_t> remaining;
        remaining.reserve(indices.size() - bad_indices.size());
        for (std::size_t idx : indices) {
            if (!bad_indices.contains(idx)) {
                remaining.push_back(idx);
            }
        }
        probe_batch(req, items, remaining, type_probe, outcomes, probe_file,
                    invocations);
        return;
    }

    // Fallback: binary split to isolate syntax-breaking macros.
    std::size_t mid = indices.size() / 2;
    std::vector<std::size_t> left(indices.begin(),
                                  indices.begin() + static_cast<std::ptrdiff_t>(mid));
    std::vector<std::size_t> right(indices.begin() + static_cast<std::ptrdiff_t>(mid),
                                   indices.end());
    probe_batch(req, items, left, type_probe, outcomes, probe_file, invocations);
    probe_batch(req, items, right, type_probe, outcomes, probe_file, invocations);
}

Discovery discover(const Request &req) {
    const auto start = Clock::now();
    Discovery d;
    const auto empty_file = req.scratch / "macro_baseline.cpp";
    const auto unit_file = req.scratch / "macro_unit.cpp";
    atomic_write(empty_file, "");
    atomic_write(unit_file, req.unit_source);

    // Pass 1: baseline predefined macros (-E -dM).
    std::map<std::string, std::string> baseline;
    {
        ProcessSpec spec;
        spec.args = req.discovery_command;
        append(spec.args, {"-E", "-dM", "-x", "c++", empty_file.string()});
        spec.scratch = req.scratch;
        spec.merge_output = false;
        auto res = process(spec);
        if (res.code == 0) {
            baseline = parse_dm_output(res.output);
        }
    }

    // Pass 2: chronological preprocessor trace (-E -dD).
    {
        ProcessSpec spec;
        spec.args = req.discovery_command;
        append(spec.args, {"-E", "-dD", "-x", "c++", unit_file.string()});
        spec.scratch = req.scratch;
        spec.merge_output = false;
        auto res = process(spec);
        if (res.code != 0) {
            throw Error("macro discovery preprocessing failed: " +
                            trim(res.stderr_output),
                        1);
        }
        d.active = parse_dd_output(res.output, unit_file.string());
    }

    for (const auto &[name, cand] : d.active) {
        auto bit = baseline.find(name);
        if (bit != baseline.end() && bit->second == full_define_body(cand)) {
            d.baseline_unchanged.insert(name);
            continue;
        }
        if (cand.origin.empty() || !req.owned || !req.owned(cand.origin)) {
            continue;
        }
        d.owned.push_back(cand);
    }

    std::ranges::sort(d.owned, [](const MacroCandidate &a,
                                  const MacroCandidate &b) {
        if (a.origin != b.origin) {
            return a.origin < b.origin;
        }
        if (a.line != b.line) {
            return a.line < b.line;
        }
        return a.name < b.name;
    });
    d.milliseconds = std::chrono::duration<double, std::milli>(
                         Clock::now() - start)
                         .count();
    return d;
}

bool bad_exported_type(std::string_view qual_type) {
    return qual_type.empty() || qual_type == "auto" ||
           qual_type == "const auto" ||
           qual_type.find("(unnamed") != std::string_view::npos ||
           qual_type.find("(anonymous") != std::string_view::npos ||
           qual_type.find("<dependent") != std::string_view::npos;
}

} // namespace

std::string_view kind_name(MacroKind kind) {
    switch (kind) {
    case MacroKind::Constant:
        return "constant";
    case MacroKind::StringLiteral:
        return "string_literal";
    case MacroKind::TypeAlias:
        return "type_alias";
    case MacroKind::FunctionLike:
        return "function_like";
    case MacroKind::Variadic:
        return "variadic";
    case MacroKind::TokenPasting:
        return "token_pasting";
    case MacroKind::Stringification:
        return "stringification";
    case MacroKind::ContextDependent:
        return "context_dependent";
    case MacroKind::Configuration:
        return "configuration";
    case MacroKind::IncludeGuard:
        return "include_guard";
    case MacroKind::Unsupported:
        return "unsupported";
    }
    return "unsupported";
}

std::string_view destination_name(MacroDestination dest) {
    switch (dest) {
    case MacroDestination::Module:
        return "module";
    case MacroDestination::MacroHeader:
        return "macro_header";
    case MacroDestination::CompatibilityHeader:
        return "compatibility_header";
    case MacroDestination::Ignored:
        return "ignored";
    }
    return "ignored";
}

bool parse_define_line(std::string_view body, MacroCandidate &out) {
    body = trim_sv(body);
    if (body.empty() || !is_ident_start(body[0])) {
        return false;
    }
    std::size_t i = 0;
    while (i < body.size() && is_ident_char(body[i])) {
        ++i;
    }
    out = MacroCandidate{};
    out.name = std::string(body.substr(0, i));
    // Function-like macro requires '(' immediately after the name (no space).
    if (i < body.size() && body[i] == '(') {
        out.function_like = true;
        auto close = body.find(')', i + 1);
        if (close == std::string_view::npos) {
            return false;
        }
        auto param_list = trim_sv(body.substr(i + 1, close - (i + 1)));
        std::size_t p = 0;
        while (p < param_list.size()) {
            auto comma = param_list.find(',', p);
            auto raw = trim_sv(param_list.substr(
                p, comma == std::string_view::npos ? std::string_view::npos
                                                   : comma - p));
            if (raw == "...") {
                out.variadic = true;
            } else if (raw.ends_with("...")) {
                out.variadic = true;
                auto pname = trim_sv(raw.substr(0, raw.size() - 3));
                if (!pname.empty()) {
                    out.parameters.emplace_back(pname);
                }
            } else if (!raw.empty()) {
                out.parameters.emplace_back(raw);
            }
            if (comma == std::string_view::npos) {
                break;
            }
            p = comma + 1;
        }
        i = close + 1;
    }
    out.replacement = std::string(trim_sv(body.substr(i)));
    out.dependencies = extract_dependencies(out);
    return true;
}

std::map<std::string, std::string> parse_dm_output(std::string_view text) {
    std::map<std::string, std::string> out;
    std::size_t start = 0;
    while (start < text.size()) {
        auto nl = text.find('\n', start);
        auto line = text.substr(start, nl == std::string_view::npos
                                           ? std::string_view::npos
                                           : nl - start);
        start = nl == std::string_view::npos ? text.size() : nl + 1;
        if (!line.starts_with("#define ")) {
            continue;
        }
        MacroCandidate c;
        if (parse_define_line(line.substr(8), c)) {
            out[c.name] = full_define_body(c);
        }
    }
    return out;
}

std::map<std::string, MacroCandidate>
parse_dd_output(std::string_view text, std::string_view unit_name) {
    std::map<std::string, MacroCandidate> active;
    std::string current_file;
    unsigned current_line = 0;
    std::size_t start = 0;
    while (start < text.size()) {
        auto nl = text.find('\n', start);
        auto line = text.substr(start, nl == std::string_view::npos
                                           ? std::string_view::npos
                                           : nl - start);
        start = nl == std::string_view::npos ? text.size() : nl + 1;
        if (line.empty() || line[0] != '#') {
            continue;
        }
        unsigned parsed_line = 0;
        std::string parsed_file;
        if (parse_line_marker(line, parsed_line, parsed_file)) {
            current_line = parsed_line;
            current_file = std::move(parsed_file);
            continue;
        }
        if (line.starts_with("#define ")) {
            MacroCandidate c;
            if (parse_define_line(line.substr(8), c)) {
                if (!is_synthetic_file(current_file, unit_name)) {
                    c.origin = current_file;
                    c.line = current_line;
                }
                active[c.name] = std::move(c);
            }
            continue;
        }
        if (line.starts_with("#undef ")) {
            auto rest = trim_sv(line.substr(7));
            std::size_t i = 0;
            while (i < rest.size() && is_ident_char(rest[i])) {
                ++i;
            }
            if (i > 0) {
                active.erase(std::string(rest.substr(0, i)));
            }
        }
    }
    return active;
}

Strings extract_dependencies(const MacroCandidate &candidate) {
    std::unordered_set<std::string_view> params;
    for (const auto &p : candidate.parameters) {
        params.insert(p);
    }
    params.insert("__VA_ARGS__");
    params.insert("__VA_OPT__");

    std::set<std::string> deps;
    const auto &r = candidate.replacement;
    std::size_t i = 0;
    while (i < r.size()) {
        char c = r[i];
        if (c == '"' || c == '\'') {
            char q = r[i++];
            while (i < r.size() && r[i] != q) {
                if (r[i] == '\\' && i + 1 < r.size()) {
                    ++i;
                }
                ++i;
            }
            if (i < r.size()) {
                ++i;
            }
            continue;
        }
        if (is_ident_start(c)) {
            std::size_t start = i++;
            while (i < r.size() && is_ident_char(r[i])) {
                ++i;
            }
            auto tok = std::string_view(r).substr(start, i - start);
            if (!params.contains(tok) && tok != candidate.name &&
                !is_cpp_keyword(tok)) {
                deps.emplace(tok);
            }
            continue;
        }
        ++i;
    }
    return Strings(deps.begin(), deps.end());
}

MacroKind classify_preliminary(const MacroCandidate &candidate) {
    if (looks_like_include_guard(candidate)) {
        return MacroKind::IncludeGuard;
    }
    if (has_token_pasting(candidate.replacement)) {
        return MacroKind::TokenPasting;
    }
    if (has_stringification(candidate)) {
        return MacroKind::Stringification;
    }
    if (candidate.variadic || contains_ident(candidate.replacement, "__VA_ARGS__") ||
        contains_ident(candidate.replacement, "__VA_OPT__")) {
        return MacroKind::Variadic;
    }
    if (is_context_dependent(candidate.replacement)) {
        return MacroKind::ContextDependent;
    }
    if (candidate.function_like) {
        return MacroKind::FunctionLike;
    }
    auto repl = trim_sv(candidate.replacement);
    if (repl.empty()) {
        return MacroKind::Configuration;
    }
    if (repl == candidate.name) {
        return MacroKind::Configuration;
    }
    if (is_reserved_identifier(candidate.name) || is_cpp_keyword(candidate.name)) {
        return MacroKind::Unsupported;
    }
    // Default object-like non-empty candidate: let Clang AST decide.
    return MacroKind::Constant;
}

std::vector<ProbeNode> parse_probe_ast(std::string_view json_text) {
    ProbeJsonParser parser(json_text);
    return parser.parse();
}

std::vector<MacroCandidate>
transitive_closure(const std::vector<MacroCandidate> &roots,
                   const std::map<std::string, MacroCandidate> &owned_map) {
    // Collect reachable macros, then emit in topological order (helpers before
    // dependents), breaking ties and cycles deterministically by (origin, line, name).
    std::set<std::string> visited;
    std::queue<std::string> q;
    for (const auto &r : roots) {
        if (visited.insert(r.name).second) {
            q.push(r.name);
        }
    }
    while (!q.empty()) {
        auto name = std::move(q.front());
        q.pop();
        auto it = owned_map.find(name);
        if (it == owned_map.end()) {
            continue;
        }
        for (const auto &dep : it->second.dependencies) {
            if (owned_map.contains(dep) && visited.insert(dep).second) {
                q.push(dep);
            }
        }
    }

    std::vector<std::string> sorted(visited.begin(), visited.end());
    std::ranges::sort(sorted, [&](const std::string &na, const std::string &nb) {
        const auto &a = owned_map.at(na);
        const auto &b = owned_map.at(nb);
        if (a.origin != b.origin) {
            return a.origin < b.origin;
        }
        if (a.line != b.line) {
            return a.line < b.line;
        }
        return a.name < b.name;
    });

    std::set<std::string> done;
    std::set<std::string> active;
    std::vector<MacroCandidate> out;
    out.reserve(sorted.size());
    std::function<void(const std::string &)> emit = [&](const std::string &name) {
        if (done.contains(name) || active.contains(name)) {
            return;
        }
        auto it = owned_map.find(name);
        if (it == owned_map.end()) {
            return;
        }
        active.insert(name);
        for (const auto &dep : it->second.dependencies) {
            if (visited.contains(dep)) {
                emit(dep);
            }
        }
        active.erase(name);
        done.insert(name);
        out.push_back(it->second);
    };
    for (const auto &name : sorted) {
        emit(name);
    }
    return out;
}

Result extract(const Request &request) {
    Result result;
    if (!request.options.enabled()) {
        return result;
    }
    fs::create_directories(request.scratch);
    auto disc = discover(request);
    result.discovered = disc.active.size();
    result.owned = disc.owned.size();
    result.discovery_ms = disc.milliseconds;
    result.used_pch = request.probe_uses_pch;

    std::map<std::string, MacroCandidate> owned_map;
    for (const auto &c : disc.owned) {
        owned_map.emplace(c.name, c);
    }

    // Preliminary classification.
    result.analyses.reserve(disc.owned.size());
    std::vector<std::size_t> const_candidates;
    std::vector<MacroCandidate> inc_roots;
    for (std::size_t i = 0; i < disc.owned.size(); ++i) {
        const auto &c = disc.owned[i];
        MacroAnalysis a;
        a.candidate = c;
        a.kind = classify_preliminary(c);
        bool selected = matches_prefix_filters(c.name, request.options);
        if (a.kind == MacroKind::IncludeGuard) {
            a.destination = MacroDestination::Ignored;
            a.reason = "include_guard";
        } else if (a.kind == MacroKind::TokenPasting ||
                   a.kind == MacroKind::Stringification ||
                   a.kind == MacroKind::Variadic ||
                   a.kind == MacroKind::ContextDependent ||
                   a.kind == MacroKind::FunctionLike) {
            a.reason = std::string(kind_name(a.kind));
            if (selected && request.options.emit_macro_header) {
                a.destination = MacroDestination::MacroHeader;
                inc_roots.push_back(c);
            } else if (selected && request.options.emit_compat_header) {
                a.destination = MacroDestination::CompatibilityHeader;
            } else {
                a.destination = MacroDestination::Ignored;
                if (!selected) {
                    a.reason = "filtered_out";
                }
            }
        } else if (a.kind == MacroKind::Configuration) {
            a.reason = "configuration_macro";
            a.destination = (selected && request.options.emit_compat_header)
                                ? MacroDestination::CompatibilityHeader
                                : MacroDestination::Ignored;
        } else if (a.kind == MacroKind::Unsupported) {
            a.destination = MacroDestination::Ignored;
            a.reason = is_cpp_keyword(c.name) ? "cpp_keyword"
                                              : "reserved_identifier";
        } else {
            // Object-like non-empty candidate.
            if (!selected) {
                a.destination = MacroDestination::Ignored;
                a.reason = "filtered_out";
            } else if (request.existing_global_names.contains(c.name)) {
                a.kind = MacroKind::Unsupported;
                a.destination = MacroDestination::Ignored;
                a.reason = "collides_with_exported_declaration";
            } else if (request.options.constants || request.options.types) {
                const_candidates.push_back(i);
            } else if (request.options.emit_compat_header) {
                a.destination = MacroDestination::CompatibilityHeader;
                a.reason = "compat_header";
            } else {
                a.destination = MacroDestination::Ignored;
                a.reason = "conversion_disabled";
            }
        }
        result.analyses.push_back(std::move(a));
    }

    const auto probe_start = Clock::now();
    const auto probe_file = request.scratch / "macro_probe.cpp";
    const std::size_t batch_size =
        request.options.batch_size == 0 ? 256 : request.options.batch_size;

    // Constant probing (also identifies candidates that fail and may be types).
    std::vector<std::size_t> type_candidates;
    if (!const_candidates.empty()) {
        std::vector<ProbeOutcome> outcomes(result.analyses.size());
        if (request.options.constants) {
            for (std::size_t off = 0; off < const_candidates.size();
                 off += batch_size) {
                std::size_t end =
                    std::min(off + batch_size, const_candidates.size());
                std::vector<std::size_t> batch(
                    const_candidates.begin() + static_cast<std::ptrdiff_t>(off),
                    const_candidates.begin() + static_cast<std::ptrdiff_t>(end));
                probe_batch(request, result.analyses, batch, false, outcomes,
                            probe_file, result.probe_invocations);
            }
        }
        for (std::size_t idx : const_candidates) {
            auto &a = result.analyses[idx];
            if (request.options.constants && outcomes[idx].ok &&
                !bad_exported_type(outcomes[idx].node.qualified_type)) {
                const auto &node = outcomes[idx].node;
                if (node.has_string_literal &&
                    !node.string_literal_value.empty()) {
                    auto elem =
                        string_literal_element_type(node.string_literal_type);
                    if (!elem.empty()) {
                        a.kind = MacroKind::StringLiteral;
                        a.destination = MacroDestination::Module;
                        a.qualified_type = node.string_literal_type;
                        a.literal_value = node.string_literal_value;
                        a.literal_elem_type = elem;
                        a.strategy = "constexpr_char_array";
                        a.validated = true;
                        a.exportable = true;
                        continue;
                    }
                }
                a.kind = MacroKind::Constant;
                a.destination = MacroDestination::Module;
                a.qualified_type = node.qualified_type;
                a.strategy = "inline_constexpr";
                a.validated = true;
                a.exportable = true;
                continue;
            }
            if (request.options.types) {
                type_candidates.push_back(idx);
            } else {
                a.kind = MacroKind::Unsupported;
                a.destination = request.options.emit_compat_header
                                    ? MacroDestination::CompatibilityHeader
                                    : MacroDestination::Ignored;
                a.reason = "failed_semantic_probe";
                a.diagnostic = outcomes[idx].diagnostic;
            }
        }
    }

    // Type alias probing.
    if (!type_candidates.empty()) {
        std::vector<ProbeOutcome> outcomes(result.analyses.size());
        for (std::size_t off = 0; off < type_candidates.size();
             off += batch_size) {
            std::size_t end =
                std::min(off + batch_size, type_candidates.size());
            std::vector<std::size_t> batch(
                type_candidates.begin() + static_cast<std::ptrdiff_t>(off),
                type_candidates.begin() + static_cast<std::ptrdiff_t>(end));
            probe_batch(request, result.analyses, batch, true, outcomes,
                        probe_file, result.probe_invocations);
        }
        for (std::size_t idx : type_candidates) {
            auto &a = result.analyses[idx];
            if (outcomes[idx].ok &&
                !bad_exported_type(outcomes[idx].node.qualified_type)) {
                a.kind = MacroKind::TypeAlias;
                a.destination = MacroDestination::Module;
                a.qualified_type = outcomes[idx].node.qualified_type;
                a.strategy = "using_alias";
                a.validated = true;
                a.exportable = true;
            } else {
                a.kind = MacroKind::Unsupported;
                a.destination = request.options.emit_compat_header
                                    ? MacroDestination::CompatibilityHeader
                                    : MacroDestination::Ignored;
                a.reason = "failed_semantic_probe";
                if (!outcomes[idx].diagnostic.empty()) {
                    a.diagnostic = outcomes[idx].diagnostic;
                }
            }
        }
    }
    result.probe_ms = std::chrono::duration<double, std::milli>(
                          Clock::now() - probe_start)
                          .count();

    // Populate convenience lists (sorted deterministically by name).
    for (const auto &a : result.analyses) {
        if (a.destination != MacroDestination::Module) {
            continue;
        }
        if (a.kind == MacroKind::Constant) {
            result.module_constants.push_back(a);
        } else if (a.kind == MacroKind::StringLiteral) {
            result.module_strings.push_back(a);
        } else if (a.kind == MacroKind::TypeAlias) {
            result.module_types.push_back(a);
        }
    }
    auto by_name = [](const MacroAnalysis &x, const MacroAnalysis &y) {
        return x.candidate.name < y.candidate.name;
    };
    std::ranges::sort(result.module_constants, by_name);
    std::ranges::sort(result.module_strings, by_name);
    std::ranges::sort(result.module_types, by_name);

    if (request.options.emit_macro_header && !inc_roots.empty()) {
        result.macro_header_defs = transitive_closure(inc_roots, owned_map);
    }

    if (request.options.emit_compat_header) {
        for (const auto &a : result.analyses) {
            if (a.kind == MacroKind::IncludeGuard) {
                continue;
            }
            if (!matches_prefix_filters(a.candidate.name, request.options)) {
                continue;
            }
            if (a.candidate.name == trim(a.candidate.replacement) ||
                is_cpp_keyword(a.candidate.name)) {
                continue;
            }
            result.compat_header_defs.push_back(a.candidate);
        }
        // Keep definition order (disc.owned is already sorted by origin/line/name).
    }

    return result;
}

std::string module_sections(std::string_view module_name, const Result &result) {
    bool has_collision_undef = false;
    for (const auto &a : result.analyses) {
        if (!a.candidate.function_like &&
            a.reason == "collides_with_exported_declaration") {
            has_collision_undef = true;
            break;
        }
    }
    if (result.exported_count() == 0 && !has_collision_undef) {
        return {};
    }
    const std::string detail_ns =
        "cxx_make_module_" + sanitize_ident(module_name) + "_detail";
    std::ostringstream out;
    out << '\n';
    // Phase 1: capture all constants and type aliases before any #undef.
    const bool need_detail =
        !result.module_constants.empty() || !result.module_types.empty();
    if (need_detail) {
        out << "namespace " << detail_ns << " {\n";
        for (std::size_t i = 0; i < result.module_constants.size(); ++i) {
            out << "inline constexpr auto macro_" << i << " = "
                << result.module_constants[i].candidate.name << ";\n";
        }
        for (std::size_t i = 0; i < result.module_types.size(); ++i) {
            out << "using type_" << i << " = "
                << result.module_types[i].candidate.name << ";\n";
        }
        out << "} // namespace " << detail_ns << "\n\n";
    }
    // Phase 2: remove the replaced macro definitions (and any object-like
    // macro colliding with an exported declaration so `using ::name;` in the
    // module purview is not macro-expanded).
    for (const auto &c : result.module_constants) {
        out << "#undef " << c.candidate.name << '\n';
    }
    for (const auto &s : result.module_strings) {
        out << "#undef " << s.candidate.name << '\n';
    }
    for (const auto &t : result.module_types) {
        out << "#undef " << t.candidate.name << '\n';
    }
    for (const auto &a : result.analyses) {
        if (!a.candidate.function_like &&
            a.reason == "collides_with_exported_declaration") {
            out << "#undef " << a.candidate.name << '\n';
        }
    }
    // Phase 3: export C++ declarations under the original names.
    out << "\nexport {\n";
    for (std::size_t i = 0; i < result.module_constants.size(); ++i) {
        out << "inline constexpr auto "
            << result.module_constants[i].candidate.name << " = " << detail_ns
            << "::macro_" << i << ";\n";
    }
    for (const auto &s : result.module_strings) {
        out << "inline constexpr " << s.literal_elem_type << " "
            << s.candidate.name << "[] = " << s.literal_value << ";\n";
    }
    for (std::size_t i = 0; i < result.module_types.size(); ++i) {
        out << "using " << result.module_types[i].candidate.name << " = "
            << detail_ns << "::type_" << i << ";\n";
    }
    out << "}\n";
    return out.str();
}

std::string format_macro_header(std::string_view module_name,
                                const std::vector<MacroCandidate> &defs,
                                bool compat) {
    std::ostringstream out;
    out << "// Generated by cxx_make_module for module " << module_name << ".\n";
    if (compat) {
        out << "// Compatibility header: restores original package macros.\n"
            << "// WARNING: including this header redefines names that may also\n"
            << "// be exported as C++ constants or aliases by the module.\n";
    } else {
        out << "// Preprocessor-only macros (function-like, variadic, token "
               "pasting,\n"
            << "// stringification, context-dependent) and their package "
               "dependencies.\n";
    }
    out << "#pragma once\n\n";
    std::string last_origin;
    for (const auto &d : defs) {
        if (d.origin != last_origin) {
            if (!last_origin.empty()) {
                out << '\n';
            }
            if (!d.origin.empty()) {
                out << "// From " << d.origin << '\n';
            }
            last_origin = d.origin;
        }
        out << format_define_line(d) << '\n';
    }
    return out.str();
}

std::string report_json(const Result &result, std::string_view module_name) {
    std::ostringstream out;
    const std::string cppm_dest = std::string(module_name) + ".cppm";
    const std::string inc_dest = std::string(module_name) + ".inc";
    const std::string compat_dest = std::string(module_name) + "-compat.inc";
    out << "{\"discovered\": " << result.discovered
        << ", \"owned\": " << result.owned
        << ", \"exported\": " << result.exported_count()
        << ", \"constants\": " << result.module_constants.size()
        << ", \"strings\": " << result.module_strings.size()
        << ", \"types\": " << result.module_types.size()
        << ", \"macro-header\": " << result.macro_header_defs.size()
        << ", \"compat-header\": " << result.compat_header_defs.size()
        << ", \"probe-invocations\": " << result.probe_invocations
        << ", \"used-pch\": " << (result.used_pch ? "true" : "false")
        << ", \"discovery-milliseconds\": "
        << static_cast<long>(result.discovery_ms)
        << ", \"probe-milliseconds\": " << static_cast<long>(result.probe_ms)
        << ", \"entries\": [";
    for (std::size_t i = 0; i < result.analyses.size(); ++i) {
        const auto &a = result.analyses[i];
        std::string dest = "ignored";
        if (a.destination == MacroDestination::Module) {
            dest = cppm_dest;
        } else if (a.destination == MacroDestination::MacroHeader) {
            dest = inc_dest;
        } else if (a.destination == MacroDestination::CompatibilityHeader) {
            dest = compat_dest;
        }
        out << (i ? ",\n    " : "\n    ")
            << "{\"name\": " << json::quote(a.candidate.name)
            << ", \"kind\": " << json::quote(kind_name(a.kind))
            << ", \"destination\": " << json::quote(dest)
            << ", \"origin\": " << json::quote(a.candidate.origin)
            << ", \"line\": " << a.candidate.line
            << ", \"validated\": " << (a.validated ? "true" : "false");
        if (!a.qualified_type.empty()) {
            out << ", \"type\": " << json::quote(a.qualified_type);
        }
        if (!a.strategy.empty()) {
            out << ", \"strategy\": " << json::quote(a.strategy);
        }
        if (!a.reason.empty()) {
            out << ", \"reason\": " << json::quote(a.reason);
        }
        if (!a.candidate.dependencies.empty()) {
            out << ", \"dependencies\": [";
            for (std::size_t j = 0; j < a.candidate.dependencies.size(); ++j) {
                out << (j ? ", " : "")
                    << json::quote(a.candidate.dependencies[j]);
            }
            out << ']';
        }
        if (!a.diagnostic.empty()) {
            out << ", \"diagnostic\": " << json::quote(a.diagnostic);
        }
        out << '}';
    }
    if (!result.analyses.empty()) {
        out << "\n  ";
    }
    out << "]}";
    return out.str();
}

} // namespace cxx::macro
