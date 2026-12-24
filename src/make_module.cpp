#include "make_module.hpp"
#include "ast_prefix.hpp"
#include "clang_ast.hpp"
#include "internal.hpp"
#include "json.hpp"
#include "macro_extract.hpp"
#include "module_facade.hpp"
#include "project_inspect.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <future>
#include <iostream>
#include <iterator>
#include <optional>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace cxx::modgen {
namespace {

constexpr std::string_view kVersion = "0.1.0";
constexpr int kFormat = 1;

struct Settings {
    fs::path path;
    std::string package, name, module_name, compiler = "clang++",
                                            standard = "c++23";
    std::string macros = "none";
    macro::Options macro_options;
    Strings headers, excluded_headers, prelude, cflags, libs, pkg_config_path;
    facade::Filters filters;
    Strings validate; // compilers; empty: automatic
    bool no_validate = false, require_all = false, publish = false,
         inspect_only = false, print = false, force = false,
         gcc14_unnamed_enums = false, disable_wrap_static = false,
         export_public_usings = false;
    // Explicit CMake operations.
    std::string cmake_package, cmake_target, build_compiler;
    fs::path compare; // an existing interface to compare the names with
    // How the AST is read (--ast-pch): off (the whole unit is dumped), auto
    // (the external headers a precompiled prefix can hold are left out of
    // the dump when that is provably the same unit; otherwise the whole
    // unit), on (as auto, but an error instead of the fallback) or verify
    // (both, compared; the whole unit's result is used).
    std::string ast_pch = "auto";
    Strings cmake_args;
    bool build_install = false, keep_build = false;
    fs::path output;
};

[[noreturn]] void bad(const std::string &message) { throw Error(message, 2); }

std::string_view header_path(std::string_view spelling) {
    if (spelling.size() >= 2 &&
        ((spelling.front() == '<' && spelling.back() == '>') ||
         (spelling.front() == '"' && spelling.back() == '"'))) {
        return spelling.substr(1, spelling.size() - 2);
    }
    return spelling;
}

Settings parse(const Strings &args) {
    Settings s;
    bool validate_given = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto &a = args[i];
        auto value = [&](std::string_view name) -> std::string {
            if (a.size() > name.size() && a.starts_with(name) &&
                a[name.size()] == '=') {
                return a.substr(name.size() + 1);
            }
            if (i + 1 >= args.size()) {
                bad(std::string(name) + " requires a value");
            }
            return args[++i];
        };
        auto is = [&](std::string_view name) {
            return a == name || (a.starts_with(name) && a.size() > name.size() &&
                                 a[name.size()] == '=');
        };
        if (is("--package")) {
            s.package = value("--package");
        } else if (is("--name")) {
            s.name = value("--name");
        } else if (is("--module")) {
            s.module_name = value("--module");
        } else if (is("--macros")) {
            s.macros = value("--macros");
            s.macro_options.constants = false;
            s.macro_options.types = false;
            if (s.macros == "none") {
                // both false
            } else {
                std::string rest = s.macros;
                for (;;) {
                    auto comma = rest.find(',');
                    auto part = rest.substr(0, comma);
                    if (part == "constants") {
                        s.macro_options.constants = true;
                    } else if (part == "types") {
                        s.macro_options.types = true;
                    } else {
                        bad("--macros is none, constants, types or constants,types");
                    }
                    if (comma == std::string::npos) {
                        break;
                    }
                    rest = rest.substr(comma + 1);
                }
            }
        } else if (is("--macro-prefix")) {
            s.macro_options.prefixes.push_back(value("--macro-prefix"));
        } else if (is("--exclude-macro")) {
            s.macro_options.exclude.push_back(value("--exclude-macro"));
        } else if (a == "--emit-macro-header") {
            s.macro_options.emit_macro_header = true;
        } else if (a == "--emit-compat-header") {
            s.macro_options.emit_compat_header = true;
        } else if (a == "--gcc14-unnamed-enums") {
            s.gcc14_unnamed_enums = true;
        } else if (a == "--disable-wrap-static") {
            s.disable_wrap_static = true;
        } else if (a == "--export-public-usings") {
            s.export_public_usings = true;
        } else if (is("--header")) {
            s.headers.push_back(value("--header"));
        } else if (is("--exclude-header") || is("--exclude-headers")) {
            const bool list = is("--exclude-headers");
            const std::string option = list ? "--exclude-headers" : "--exclude-header";
            const auto input = value(option);
            std::string_view rest = input;
            for (;;) {
                const auto comma = list ? rest.find(',') : std::string_view::npos;
                auto item = trim(rest.substr(0, comma));
                if (header_path(item).empty()) {
                    bad(option + " requires a nonempty header");
                }
                s.excluded_headers.push_back(std::move(item));
                if (comma == std::string_view::npos) {
                    break;
                }
                rest.remove_prefix(comma + 1);
            }
        } else if (is("--prelude")) {
            s.prelude.push_back(value("--prelude"));
        } else if (is("--namespace")) {
            s.filters.namespaces.push_back(value("--namespace"));
        } else if (is("--exclude")) {
            s.filters.exclude.push_back(value("--exclude"));
        } else if (is("--private-namespace")) {
            s.filters.private_suffixes.push_back(value("--private-namespace"));
        } else if (is("--export-dependency")) {
            s.filters.export_dependencies.push_back(value("--export-dependency"));
        } else if (is("--cflag")) {
            s.cflags.push_back(value("--cflag"));
        } else if (is("--lib")) {
            s.libs.push_back(value("--lib"));
        } else if (is("--pkg-config-path")) {
            s.pkg_config_path.push_back(value("--pkg-config-path"));
        } else if (is("--compiler")) {
            s.compiler = value("--compiler");
        } else if (is("--std")) {
            s.standard = value("--std");
        } else if (is("--output")) {
            s.output = value("--output");
        } else if (is("--validate")) {
            validate_given = true;
            for (const auto &c : split_args(value("--validate"))) {
                std::string rest = c;
                for (std::size_t comma; (comma = rest.find(',')) != std::string::npos;) {
                    s.validate.push_back(rest.substr(0, comma));
                    rest = rest.substr(comma + 1);
                }
                if (!rest.empty()) {
                    s.validate.push_back(rest);
                }
            }
        } else if (is("--compare")) {
            s.compare = value("--compare");
        } else if (is("--ast-pch")) {
            s.ast_pch = value("--ast-pch");
            if (s.ast_pch != "auto" && s.ast_pch != "on" &&
                s.ast_pch != "off" && s.ast_pch != "verify") {
                bad("--ast-pch is auto, on, off or verify");
            }
        } else if (is("--cmake-package")) {
            s.cmake_package = value("--cmake-package");
        } else if (is("--cmake-target")) {
            s.cmake_target = value("--cmake-target");
        } else if (is("--cmake-arg")) {
            s.cmake_args.push_back(value("--cmake-arg"));
        } else if (is("--build-compiler")) {
            s.build_compiler = value("--build-compiler");
        } else if (a == "--build-install") {
            s.build_install = true;
        } else if (a == "--keep-build") {
            s.keep_build = true;
        } else if (a == "--no-validate") {
            s.no_validate = true;
        } else if (a == "--require-all") {
            s.require_all = true;
        } else if (a == "--publish") {
            s.publish = true;
        } else if (a == "--inspect") {
            s.inspect_only = true;
        } else if (a == "--print") {
            s.print = true;
        } else if (a == "--force") {
            s.force = true;
        } else if (a == "-h" || a == "--help") {
            throw Error(usage(), 0);
        } else if (a.starts_with("-")) {
            bad("unknown option " + a + "\n" + usage());
        } else if (s.path.empty()) {
            s.path = a;
        } else {
            bad("unexpected argument " + a);
        }
    }
    if (s.no_validate && validate_given) {
        bad("--validate and --no-validate are exclusive");
    }
    if (s.no_validate && s.publish) {
        bad("--publish requires validation: an unvalidated interface never "
            "replaces a published one");
    }
    return s;
}

std::string first_line(std::string_view text) {
    auto t = trim(text);
    auto nl = t.find('\n');
    return nl == std::string::npos ? t : t.substr(0, nl);
}

// The first lines of a diagnostic, for reports.
std::string excerpt(std::string_view text, std::size_t lines = 12) {
    std::string out;
    std::size_t n = 0;
    std::istringstream in{std::string(text)};
    for (std::string line; std::getline(in, line) && n < lines; ++n) {
        out += line + "\n";
    }
    return out;
}

std::string validation_excerpt(std::string_view text) {
    for (std::size_t start = 0; start < text.size();) {
        const auto end = text.find('\n', start);
        const auto line = text.substr(start, end - start);
        if (line.starts_with("error:") || line.starts_with("fatal error:") ||
            line.contains(": error:") || line.contains(": fatal error:")) {
            return excerpt(text.substr(start));
        }
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }
    return excerpt(text);
}

std::string sanitize_module(std::string_view name) {
    std::string out;
    for (char c : name) {
        out += (std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' ||
                c == '.')
                   ? c
                   : '_';
    }
    if (out.empty() || std::isdigit(static_cast<unsigned char>(out[0])) != 0) {
        out = "m_" + out;
    }
    return out;
}

// Package directory names in the registry: no separators or dot names.
void check_component(const std::string &name, std::string_view what) {
    if (name.empty() || name == "." || name == ".." ||
        name.find_first_of("/\\\n") != std::string::npos || name.front() == '.') {
        bad("invalid " + std::string(what) + " '" + name + "'");
    }
}

struct Toolchain {
    std::string path, version, family; // family: clang or gcc
};

Toolchain identify(const std::string &compiler) {
    Toolchain t;
    try {
        t.path = find_executable(compiler);
    } catch (const Error &) {
        return t;
    }
    auto r = process(ProcessSpec{{t.path, "--version"}, {}, false});
    t.version = first_line(r.output);
    t.family = t.version.find("clang") != std::string::npos ? "clang" : "gcc";
    return t;
}

int gcc_major(const Toolchain &t) {
    auto r = process(ProcessSpec{{t.path, "-dumpversion"}, {}, false});
    return std::atoi(first_line(r.output).c_str());
}

struct Step {
    std::string name;
    bool ok = false;
    int exit_code = 0;
    double ms = 0;
    std::string diagnostics;
    std::string hint;
};

struct Validation {
    Toolchain toolchain;
    bool required = false;
    std::vector<Step> steps;
    bool ok() const {
        return !steps.empty() && std::ranges::all_of(steps, &Step::ok);
    }
};

Step run_step(std::string name, const Strings &args, const fs::path &scratch) {
    Step step;
    step.name = std::move(name);
    const auto start = std::chrono::steady_clock::now();
    ProcessSpec spec{args, scratch, false};
    auto r = process(spec);
    step.ms = std::chrono::duration<double, std::milli>(
                  std::chrono::steady_clock::now() - start)
                  .count();
    step.ok = r.code == 0;
    step.exit_code = r.code;
    if (!step.ok) {
        step.diagnostics = r.stderr_output.empty() ? std::move(r.output)
                                                   : std::move(r.stderr_output);
    }
    return step;
}

// How the declarations were read, for generation.json and the summary.
struct AstMethod {
    std::string method = "conventional"; // or "precompiled-prefix"
    std::string fallback;                // why the whole unit was dumped (auto)
    std::size_t candidates = 0, precompiled = 0, files = 0, dumps = 0;
    std::string prefix_header; // the precompiled prefix's source
    std::string pch;           // "hit" or "built"
    double analysis_ms = 0, pch_ms = 0, locate_ms = 0, dump_ms = 0,
           check_ms = 0;
    std::size_t shortened = 0;      // prefixes the token comparison refused
    std::string difference;         // the last difference it found
    std::uint64_t prefix_bytes = 0; // the dump with the prefix (verify)
    Strings kept_out;               // dependency headers left in the dump
    Strings skipped;                // external headers left in place, and why
    Strings probe_command;          // compiler command with PCH flags, for macro probing
    bool verified = false;
};

struct Context {
    Settings settings;
    AstMethod ast;
    inspect::Project project;
    facade::Spec spec;
    facade::Facade facade;
    macro::Result macros;
    std::string macro_header_text;
    std::string compat_header_text;
    ast::DumpResult dump;
    Toolchain ast_compiler;
    std::string interface_text;
    Strings recovered_operators;
    std::vector<Validation> validations;
    Strings compile_flags; // consumer flags for the interface
    Strings link_flags;
    struct Comparison {
        fs::path reference;
        std::size_t common = 0;
        Strings only_generated, only_reference;
    };
    std::optional<Comparison> comparison;
};

std::string exported_name(const facade::Namespace &ns, const facade::Entry &e) {
    std::string out;
    for (const auto &p : ns.path) {
        out += "::" + p;
    }
    return out + "::" + e.name;
}

// OpenCV's namespace-level MatExpr operators share names with unrelated
// static overloads. Recover the declared MatExpr signatures individually.
// Forward compound assignments separately with the original overload set
// captured before the module declares its wrappers.
std::pair<std::string, std::string> opencv_operators(Context &c) {
    if (c.project.pkg_config != "opencv4") {
        return {};
    }
    std::set<std::string> mixed, internal;
    for (const auto &e : c.facade.exclusions) {
        if (e.name.starts_with("::cv::operator") || e.name == "::cv::min" ||
            e.name == "::cv::max" || e.name == "::cvRound") {
            if (e.reason == "exported using would name a function with internal linkage") {
                mixed.insert(e.name);
            } else if (e.reason == "internal linkage (static)") {
                internal.insert(e.name);
            }
        }
    }
    std::set<std::string> declarations;
    for (const auto &d : c.dump.dump.declarations) {
        const auto file = fs::path(d.file).filename();
        const bool minmax = (d.name == "min" || d.name == "max") &&
                            file == "core.hpp" && d.type.starts_with("void (");
        const bool expression = file == "mat.hpp" && d.type.starts_with("MatExpr (");
        if (d.kind != "FunctionDecl" || d.storage == "static" ||
            (!minmax && !expression) || d.type.back() != ')' ||
            !mixed.contains(facade::qualified(d))) {
            continue;
        }
        const auto params = d.type.find('(');
        declarations.insert("extern \"C++\" " + d.type.substr(0, params) +
                            d.name + d.type.substr(params) + ";\n");
        c.recovered_operators.push_back(facade::qualified(d));
    }

    std::ostringstream bridge, exports;
    if (!declarations.empty()) {
        exports << "\nexport namespace cv {\n";
        for (const auto &declaration : declarations) {
            exports << declaration;
        }
        exports << "}\n";
    }
    if (c.settings.disable_wrap_static) {
        return {bridge.str(), exports.str()};
    }
    constexpr auto bridge_name = "cxx_make_module_opencv_static_bridge";
    auto wrap = [&](std::string_view function, std::string_view name,
                    std::string_view head, std::string_view params,
                    std::string_view arguments, bool in_cv = true) {
        const auto qualified = std::string(in_cv ? "::cv::" : "::") +
                               std::string(function);
        if (!internal.contains(qualified)) {
            return;
        }
        const auto target = qualified + std::string(arguments);
        const auto call = std::string("::") + bridge_name + "::" +
                          std::string(name) + std::string(arguments);
        bridge << "\nnamespace " << bridge_name << " {\n"
               << head << name << params << " -> decltype(" << target
               << ") { return " << target << "; }\n}\n";
        exports << (in_cv ? "\nexport namespace cv { inline namespace "
                         : "\nexport inline namespace ")
                << "cxx_make_module_static_operators {\n"
                << head << function << params << " -> decltype(" << call
                << ") { return " << call << "; }\n"
                << (in_cv ? "}}\n" : "}\n");
        c.recovered_operators.push_back(qualified);
    };
    for (const auto &[op, name] : {std::pair{"+=", "add"}, {"-=", "sub"},
                                  {"*=", "mul"}, {"/=", "div"}, {"|=", "unite"}}) {
        wrap(std::string("operator") + op, name,
             "template<class L, class R> requires std::is_base_of_v<cv::Mat, L>\nauto ",
             "(L& a, const R& b)", "(a, b)");
    }
    wrap("operator&", "intersect", "template<class T> auto ",
         "(const cv::Rect_<T>& a, const cv::Rect_<T>& b)", "(a, b)");
    wrap("operator|=", "unite", "template<class T> auto ",
         "(cv::Rect_<T>& a, const cv::Rect_<T>& b)", "(a, b)");
    wrap("operator*=", "mul", "template<class T, int N, class R> auto ",
         "(cv::Vec<T, N>& a, const R& b)", "(a, b)");
    for (const auto &[op, name] : {std::pair{"==", "eq"}, {"!=", "ne"}, {"<", "lt"},
                                  {">", "gt"}, {"<=", "le"}, {">=", "ge"}, {"-", "sub"}}) {
        wrap(std::string("operator") + op, name, "auto ",
             "(const cv::MatConstIterator& a, const cv::MatConstIterator& b)", "(a, b)");
    }
    for (const auto *iterator : {"cv::MatIterator_<T>", "cv::MatConstIterator_<T>"}) {
        const auto first = "(const " + std::string(iterator) + "& a, ";
        wrap("operator+", "add", "template<class T> auto ", first + "std::ptrdiff_t b)", "(a, b)");
        wrap("operator+", "add", "template<class T> auto ",
             "(std::ptrdiff_t a, const " + std::string(iterator) + "& b)", "(a, b)");
        wrap("operator-", "sub", "template<class T> auto ", first + "std::ptrdiff_t b)", "(a, b)");
    }
    for (const auto *type : {"int", "float", "double"}) {
        wrap("cvRound", "round", "inline auto ", "(" + std::string(type) + " a)", "(a)", false);
    }
    return {bridge.str(), exports.str()};
}

bool gcc14_guarded(const facade::Namespace &ns, const facade::Entry &e) {
    return facade::gcc14_redeclared(ns.path, e);
}

// An importer naming every exported name where it is exported: a name the
// module does not export (or exports unusably) fails to compile.
std::string probe_unit(const Context &c) {
    std::ostringstream out;
    out << "import " << c.facade.module_name << ";\n";
    for (const auto &name : std::set<std::string>(c.recovered_operators.begin(),
                                                 c.recovered_operators.end())) {
        out << "using " << name << ";\n";
    }
    std::size_t n = 0;
    for (const auto &ns : c.facade.namespaces) {
        out << "namespace cxx_make_module_probe_" << n++ << " {\n";
        for (const auto &e : ns.entries) {
            bool guarded = gcc14_guarded(ns, e);
            if (guarded) {
                out << "#if !defined(__GNUC__) || defined(__clang__) || "
                       "__GNUC__ >= 15\n";
            }
            out << "using " << exported_name(ns, e) << ";\n";
            if (guarded) {
                out << "#endif\n";
            }
        }
        out << "}\n";
    }
    if (c.macros.exported_count() > 0) {
        out << "namespace cxx_make_module_macro_check {\n";
        for (std::size_t i = 0; i < c.macros.module_constants.size(); ++i) {
            const auto &m = c.macros.module_constants[i];
            out << "constexpr auto mc_" << i << " = ::" << m.candidate.name
                << ";\n";
        }
        for (std::size_t i = 0; i < c.macros.module_strings.size(); ++i) {
            const auto &m = c.macros.module_strings[i];
            out << "constexpr const auto &ms_" << i << " = ::"
                << m.candidate.name << ";\n";
        }
        for (std::size_t i = 0; i < c.macros.module_types.size(); ++i) {
            const auto &m = c.macros.module_types[i];
            out << "using mt_" << i << " = ::" << m.candidate.name << ";\n";
        }
        out << "}\n";
    }
    out << "int main() {}\n";
    return out.str();
}

std::string header_unit(const Context &c) {
    std::ostringstream out;
    for (const auto &line : c.spec.prelude) {
        out << line << '\n';
    }
    for (const auto &h : c.spec.headers) {
        out << "#include " << h << '\n';
    }
    return out.str();
}

// The unit's AST, whole: every declaration of every header.
void conventional_dump(Context &c, const fs::path &scratch, std::ostream &err) {
    auto unit = scratch / "facade-ast.cpp";
    write_file(unit, header_unit(c));
    ast::DumpRequest request;
    request.command = {c.ast_compiler.path, "-std=" + c.settings.standard};
    append(request.command, c.compile_flags);
    request.source = unit;
    request.scratch = scratch;
    c.dump = ast::dump_translation_unit(request);
    c.ast.dump_ms += c.dump.milliseconds;
    ++c.ast.dumps;
    if (c.dump.process.code != 0) {
        err << excerpt(c.dump.process.stderr_output, 40);
        throw Error("the headers do not compile with " + c.ast_compiler.path +
                        " and the package's flags",
                    1);
    }
    c.facade = facade::build(c.dump.dump, c.spec);
}

std::size_t line_count(const Strings &lines) {
    std::size_t n = 0;
    for (const auto &l : lines) {
        n += 1 + static_cast<std::size_t>(std::ranges::count(l, '\n'));
    }
    return n;
}

// Files declaring names like these, found through the precompiled prefix
// (-ast-dump-filter deserializes what it matches). The unqualified name is
// the filter, so more files may be found than declare the name: they only
// keep more headers in the dump.
std::set<std::string> declaring_files(const Strings &names,
                                      const Strings &command,
                                      const fs::path &source,
                                      const fs::path &scratch) {
    std::vector<std::future<ast::DumpResult>> runs;
    for (const auto &n : names) {
        auto colon = n.rfind("::");
        ast::DumpRequest request;
        request.command = command;
        request.source = source;
        request.scratch = scratch;
        request.filter = colon == std::string::npos ? n : n.substr(colon + 2);
        runs.push_back(std::async(std::launch::async, [request] {
            return ast::dump_translation_unit(request);
        }));
    }
    std::set<std::string> files;
    for (auto &r : runs) {
        auto result = r.get();
        if (result.process.code != 0) {
            throw Error("cannot locate the re-exported dependency names");
        }
        for (const auto &d : result.dump.declarations) {
            if (!d.file.empty()) {
                files.insert(ast::canonical_path(d.file));
            }
        }
    }
    return files;
}

std::string first_difference(const std::set<std::string> &a,
                             const std::set<std::string> &b) {
    for (const auto &x : a) {
        if (!b.contains(x)) {
            return x;
        }
    }
    for (const auto &x : b) {
        if (!a.contains(x)) {
            return x;
        }
    }
    return {};
}

// The AST without the declarations of a precompiled prefix of the unit's
// external headers (ast_prefix.hpp). Throws Error with the reason when the
// prefix cannot be used without changing the result.
void precompiled_dump(Context &c, const fs::path &scratch) {
    auto &a = c.ast;
    const auto dir = scratch / "ast-prefix";
    fs::create_directories(dir);
    const auto unit = dir / "unit.cpp";
    const auto unit_text = header_unit(c);
    write_file(unit, unit_text);
    Strings command{c.ast_compiler.path, "-std=" + c.settings.standard};
    append(command, c.compile_flags);

    ast::PrefixRequest request{command, unit, line_count(c.spec.prelude),
                               c.spec.roots, scratch};
    const auto analysis = ast::analyze_prefix(request);
    a.analysis_ms = analysis.milliseconds;
    for (const auto &cand : analysis.candidates) {
        a.candidates += cand.blocker != "prelude" ? 1 : 0;
    }
    if (!analysis.unsafe.empty()) {
        throw Error(analysis.unsafe);
    }

    Cache cache;
    Log log;
    // Dependency headers that must stay in the dump, learned by an earlier
    // generation of the same unit (only a hint: missing names are looked
    // for again, and an outdated entry only precompiles less).
    const auto hint =
        cache.root / "ast-prefix" /
        ("keep-" + hash(pack({pack(command), unit_text,
                              pack(c.spec.filters.export_dependencies)})));
    std::set<std::string> keep_out;
    if (safe_file(hint)) {
        std::istringstream in(read_file(hint));
        for (std::string l; std::getline(in, l);) {
            if (!l.empty()) {
                keep_out.insert(l);
            }
        }
    }
    const auto hinted = keep_out;
    // Without a hint, the headers naming a requested dependency stay in the
    // dump from the start (no PCH is built that would leave them out).
    // Names a macro forms are found below, through the PCH.
    if (!safe_file(hint) && !c.spec.filters.export_dependencies.empty()) {
        std::set<std::string> names;
        for (const auto &d : c.spec.filters.export_dependencies) {
            auto colon = d.rfind("::");
            names.insert(colon == std::string::npos ? d : d.substr(colon + 2));
        }
        keep_out = ast::files_naming(analysis, names);
    }

    // The unit without its prelude: the prelude is the prefix's first lines.
    std::string headers_text;
    for (const auto &h : c.spec.headers) {
        headers_text += "#include " + h + "\n";
    }
    const auto headers = dir / "headers.cpp";
    write_file(headers, headers_text);

    // Not the scratch directory: the script's directory is part of the
    // flags (-iquote), and so of the PCH's identity. Empty, like the
    // unit's own directory as far as lookups go.
    const auto stable_unit = cache.root / "ast-prefix" / "unit" / "unit.cpp";
    fs::create_directories(stable_unit.parent_path());
    std::set<std::size_t> pinned;
    std::map<std::size_t, std::size_t> failures_at; // token line -> failures
    // Pins what a failed comparison blames. Returns false when nothing is
    // left to pin (the comparison cannot be satisfied).
    auto pin = [&](const ast::ReorderCheck &check) {
        ++a.shortened;
        a.difference = check.difference;
        if (check.candidate) {
            return pinned.insert(*check.candidate).second;
        }
        if (check.after.empty()) {
            return false;
        }
        bool added = false;
        if (failures_at[check.line] == 0 && !check.suspects.empty()) {
            ++failures_at[check.line];
            for (auto i : check.suspects) {
                added = pinned.insert(i).second || added;
            }
            if (added) {
                return true;
            }
        }
        // The headers moved from just after the difference, twice as many
        // each time the same place fails again (the nearest first).
        const auto n = std::min<std::size_t>(
            check.after.size(), std::size_t{1} << std::min<std::size_t>(
                                    failures_at[check.line]++, 20));
        for (std::size_t i = 0; i < n; ++i) {
            added = pinned.insert(check.after[i]).second || added;
        }
        return added;
    };
    bool proven = false; // the current plan passed the comparison
    for (;;) {
        const auto plan = ast::plan_prefix(analysis, keep_out, pinned);
        a.precompiled = plan.used;
        a.files = plan.files.size();
        a.skipped = plan.skipped;
        if (plan.used == 0) {
            throw Error("no external header can be precompiled" +
                        (plan.skipped.empty() ? std::string()
                                              : ": " + plan.skipped.front()));
        }
        // The proof that moving the prefix first changes nothing the parser
        // reads. After a failure, plans are compared alone (it costs one
        // preprocessing) until one passes; the first one is compared while
        // its PCH is prepared and used.
        std::future<ast::ReorderCheck> reorder;
        if (a.shortened > 0 && !proven) {
            const auto check = ast::check_reorder(request, analysis, plan);
            a.check_ms += check.milliseconds;
            if (!check.equivalent) {
                if (!pin(check)) {
                    throw Error("the reordered unit differs: " +
                                check.difference);
                }
                continue;
            }
            proven = true;
        } else if (!proven) {
            reorder =
                std::async(std::launch::async, [&request, &analysis, &plan] {
                    return ast::check_reorder(request, analysis, plan);
                });
        }
        // Waits for the comparison if it runs: false when it failed (then
        // the plan changes).
        auto passed = [&] {
            if (!reorder.valid()) {
                return true;
            }
            const auto check = reorder.get();
            a.check_ms += check.milliseconds;
            if (check.equivalent) {
                proven = true;
                return true;
            }
            if (!pin(check)) {
                throw Error("the reordered unit differs: " + check.difference);
            }
            return false;
        };

        std::string prefix_text;
        for (const auto &l : c.spec.prelude) {
            prefix_text += l + "\n";
        }
        for (const auto &d : plan.directives) {
            prefix_text += d + "\n";
        }
        // Content-addressed: one PCH per prefix (and per command).
        const auto pdir =
            cache.root / "ast-prefix" /
            hash(pack({pack(command), prefix_text})).substr(0, 32);
        fs::create_directories(pdir);
        const auto prefix = pdir / "prefix.hpp";
        if (!safe_file(prefix) || read_file(prefix) != prefix_text) {
            atomic_write(prefix, prefix_text);
        }
        a.prefix_header = prefix.string();

        // The launcher's PCH: built from the same flags, validated by the
        // content of every header it read, reused while they are unchanged.
        Options o;
        o.compiler = c.ast_compiler.path;
        o.standard = c.settings.standard;
        o.standard_explicit = true;
        o.flags.ordered = c.compile_flags;
        o.script = stable_unit.string();
        o.pch = true;
        o.pch_header = prefix.string();
        const auto begin = Clock::now();
        auto compiler = discover(o, cache, log);
        auto pch = prepare_pch(o, compiler, cache, log, scratch);
        a.pch_ms +=
            std::chrono::duration<double, std::milli>(Clock::now() - begin)
                .count();
        if (!pch.compiled) {
            throw Error("the prefix cannot be precompiled" +
                        (compiler.bypass_reason.empty()
                             ? std::string()
                             : ": " + compiler.bypass_reason));
        }
        {
            std::error_code ec;
            auto built = fs::last_write_time(pch.artifact, ec);
            a.pch = !ec && built >= fs::file_time_type::clock::now() -
                                        std::chrono::duration_cast<
                                            fs::file_time_type::duration>(
                                            Clock::now() - begin)
                        ? "built"
                        : "hit";
        }
        // Exactly the headers the unit reads there. Files only probed
        // (__has_include) are listed too: harmless unless the unit reads
        // them elsewhere.
        std::set<std::string> read;
        const std::set<std::string> own{
            ast::canonical_path(pch.header.string()),
            ast::canonical_path(prefix.string()),
            ast::canonical_path(pch.artifact.string())};
        for (const auto &f : pch.manifest.files()) {
            auto p = ast::canonical_path(f.path);
            if (!own.contains(p)) {
                read.insert(p);
            }
        }
        std::string unexpected;
        for (const auto &f : plan.files) {
            if (!read.contains(f)) {
                unexpected = "the precompiled prefix does not read " + f +
                             ", which the unit reads there";
            }
        }
        for (const auto &f : read) {
            if (!plan.files.contains(f) && analysis.entered.contains(f)) {
                unexpected = "the precompiled prefix reads " + f +
                             ", which the unit reads elsewhere";
            }
        }
        if (!unexpected.empty()) {
            if (!passed()) {
                continue;
            }
            throw Error(unexpected);
        }

        ast::DumpRequest dump_request;
        dump_request.command = compiler.command;
        append(dump_request.command, consuming_flags(compiler, pch));
        append(dump_request.command, pch.use_flags);
        dump_request.source = headers;
        dump_request.scratch = scratch;
        a.probe_command = dump_request.command;
        c.dump = ast::dump_translation_unit(dump_request);
        a.dump_ms += c.dump.milliseconds;
        ++a.dumps;
        if (!passed()) {
            continue;
        }
        if (c.dump.process.code != 0) {
            throw Error("the headers do not compile after the precompiled "
                        "prefix: " +
                        excerpt(c.dump.process.stderr_output, 3));
        }
        auto spec = c.spec;
        spec.precompiled_prefix = true;
        c.facade = facade::build(c.dump.dump, spec);
        if (!c.facade.uncertain.empty()) {
            throw Error("a reference into the precompiled headers could "
                        "change the result: " +
                        c.facade.uncertain.front());
        }
        // Requested dependency names declared in the prefix: their headers
        // stay in the dump (and the next plan is compared again).
        Strings missing;
        for (const auto &e : c.facade.exclusions) {
            if (e.reason.starts_with("requested with --export-dependency")) {
                missing.push_back(e.name);
            }
        }
        bool again = false;
        if (!missing.empty()) {
            const auto start = Clock::now();
            for (const auto &f : declaring_files(missing, dump_request.command,
                                                 headers, scratch)) {
                if (plan.files.contains(f) && keep_out.insert(f).second) {
                    again = true;
                }
            }
            a.locate_ms +=
                std::chrono::duration<double, std::milli>(Clock::now() - start)
                    .count();
        }
        if (!again) {
            break;
        }
        proven = false;
    }
    a.kept_out.assign(keep_out.begin(), keep_out.end());
    if (keep_out != hinted) {
        std::string text;
        for (const auto &f : keep_out) {
            text += f + "\n";
        }
        atomic_write(hint, text);
    }
    a.method = "precompiled-prefix";
}

// Differences between two results for the same unit (empty: the same).
Strings facade_differences(const Context &c, const facade::Facade &x,
                           const facade::Facade &y) {
    Strings out;
    if (x.interface_unit(c.spec) != y.interface_unit(c.spec)) {
        std::set<std::string> nx, ny;
        for (const auto &ns : x.namespaces) {
            for (const auto &e : ns.entries) {
                nx.insert(exported_name(ns, e) + " -> " + e.declaration);
            }
        }
        for (const auto &ns : y.namespaces) {
            for (const auto &e : ns.entries) {
                ny.insert(exported_name(ns, e) + " -> " + e.declaration);
            }
        }
        auto d = first_difference(nx, ny);
        out.push_back("interface differs" +
                      (d.empty() ? std::string(" (order or spelling)")
                                 : ": " + d +
                                       (nx.contains(d) ? " only with the prefix"
                                                       : " only without it")));
    }
    auto keys = [](const facade::Facade &f) {
        std::multiset<std::string> k;
        for (const auto &e : f.exclusions) {
            k.insert(e.kind + " " + e.file + ":" + std::to_string(e.line));
        }
        return k;
    };
    if (keys(x) != keys(y)) {
        out.push_back("exclusions differ (" +
                      std::to_string(x.exclusions.size()) +
                      " with the prefix, " +
                      std::to_string(y.exclusions.size()) + " without)");
    }
    if (x.covered != y.covered) {
        out.push_back("covered declarations differ");
    }
    if (x.notes != y.notes) {
        out.push_back("notes differ");
    }
    return out;
}

// The AST and the facade built from it, as --ast-pch asks.
void extract(Context &c, const fs::path &scratch, std::ostream &err) {
    const auto &mode = c.settings.ast_pch;
    if (mode == "off") {
        c.ast.fallback = "--ast-pch=off";
        conventional_dump(c, scratch, err);
        return;
    }
    try {
        precompiled_dump(c, scratch);
    } catch (const Error &e) {
        if (mode == "on") {
            throw Error(std::string("--ast-pch=on: ") + e.what(), 1);
        }
        c.ast.method = "conventional";
        c.ast.fallback = e.what();
        conventional_dump(c, scratch, err);
        return;
    }
    if (mode == "verify") {
        auto with = std::move(c.facade);
        c.ast.prefix_bytes = c.dump.dump.bytes;
        conventional_dump(c, scratch, err);
        auto differences = facade_differences(c, with, c.facade);
        if (!differences.empty()) {
            for (const auto &d : differences) {
                err << "cxx_make_module: --ast-pch=verify: " << d << "\n";
            }
            throw Error(
                "--ast-pch=verify: the precompiled prefix changed the result",
                1);
        }
        c.ast.verified = true;
    }
}

Validation validate(const Context &c, const Toolchain &t, bool required,
                    const fs::path &interface, const fs::path &scratch) {
    Validation v{t, required, {}};
    const bool clang = t.family == "clang";
    const auto dir = scratch / ("validate-" + std::to_string(::getpid()) + "-" +
                                hash(t.path).substr(0, 8));
    fs::create_directories(dir);
    const auto &m = c.facade.module_name;
    Strings base{t.path, "-std=" + c.settings.standard};
    append(base, c.compile_flags);
    Strings module_args;
    fs::path bmi = dir / (m + (clang ? ".pcm" : ".gcm"));
    if (clang) {
        module_args.push_back("-fmodule-file=" + m + "=" + bmi.string());
    } else {
        write_file(dir / "module.map", m + " " + bmi.string() + "\n");
        module_args = {"-fmodules-ts", "-fmodule-mapper=" + (dir / "module.map").string()};
    }
    auto object = dir / "interface.o";
    {
        Strings args = base;
        if (clang) {
            append(args, {"-fmodule-output=" + bmi.string(), "-x", "c++-module"});
        } else {
            append(args, module_args);
            append(args, {"-x", "c++"});
        }
        append(args, {"-c", interface.string(), "-o", object.string()});
        v.steps.push_back(run_step("interface", args, dir));
        if (!v.steps.back().ok) {
            return v;
        }
    }
    // Every exported name is visible to an importer.
    write_file(dir / "probe.cpp", probe_unit(c));
    {
        Strings args = base;
        append(args, module_args);
        append(args, {"-fsyntax-only", (dir / "probe.cpp").string()});
        v.steps.push_back(run_step("names", args, dir));
        auto &names = v.steps.back();
        if (!names.ok && !clang && !c.spec.gcc14_unnamed_enums &&
            gcc_major(t) == 14 &&
            std::ranges::any_of(c.facade.namespaces, [&](const auto &ns) {
                return std::ranges::any_of(ns.entries, [&](const auto &entry) {
                    return entry.unnamed_enum_enumerator &&
                           names.diagnostics.contains("using " + exported_name(ns, entry) + ";");
                });
            })) {
            names.hint = "try --gcc14-unnamed-enums for missing enumerators of unnamed enums";
        }
    }
    // Headers and import in different translation units, linked with the
    // library and the interface object, then run.
    write_file(dir / "header_tu.cpp",
               header_unit(c) + "int cxx_make_module_header_tu() { return 0; }\n");
    write_file(dir / "import_tu.cpp",
               "import " + m + ";\nint cxx_make_module_header_tu();\n"
               "int main() { return cxx_make_module_header_tu(); }\n");
    auto header_obj = dir / "header_tu.o", import_obj = dir / "import_tu.o";
    {
        Strings args = base;
        append(args, {"-c", (dir / "header_tu.cpp").string(), "-o", header_obj.string()});
        auto a = run_step("header unit", args, dir);
        args = base;
        append(args, module_args);
        append(args, {"-c", (dir / "import_tu.cpp").string(), "-o", import_obj.string()});
        auto b = run_step("importing unit", args, dir);
        v.steps.push_back(a);
        v.steps.push_back(b);
        if (a.ok && b.ok) {
            auto exe = dir / "consumer";
            Strings link{t.path, header_obj.string(), import_obj.string(),
                         object.string(), "-o", exe.string()};
            append(link, c.link_flags);
            v.steps.push_back(run_step("link", link, dir));
            if (v.steps.back().ok) {
                v.steps.push_back(run_step("run", {exe.string()}, dir));
            }
        }
    }
    // Headers then import in one translation unit (GCC 14 cannot merge the
    // imported global module fragment with the same headers).
    if (clang) {
        write_file(dir / "same_tu.cpp",
                   header_unit(c) + "import " + m + ";\nint main() {}\n");
        Strings args = base;
        append(args, module_args);
        append(args, {"-fsyntax-only", (dir / "same_tu.cpp").string()});
        v.steps.push_back(run_step("headers and import in one unit", args, dir));
    }
    // Validate optional .inc macro headers with -I (not -isystem) so real
    // warnings inside generated headers remain visible during validation.
    if (!c.macro_header_text.empty() || !c.compat_header_text.empty()) {
        const auto inc_dir = dir / "include";
        fs::create_directories(inc_dir);
        if (!c.macro_header_text.empty()) {
            write_file(inc_dir / (m + ".inc"), c.macro_header_text);
            write_file(dir / "macro_inc_tu.cpp",
                       "import " + m + ";\n#include <" + m +
                           ".inc>\nint main() {}\n");
            Strings args = base;
            append(args, module_args);
            append(args, {"-I" + inc_dir.string(), "-fsyntax-only",
                          (dir / "macro_inc_tu.cpp").string()});
            v.steps.push_back(run_step("module with macro header", args, dir));
        }
        if (!c.compat_header_text.empty()) {
            write_file(inc_dir / (m + "-compat.inc"), c.compat_header_text);
            write_file(dir / "compat_inc_tu.cpp",
                       "#include <" + m + "-compat.inc>\nint main() {}\n");
            Strings args = base;
            append(args, {"-I" + inc_dir.string(), "-fsyntax-only",
                          (dir / "compat_inc_tu.cpp").string()});
            v.steps.push_back(run_step("compat macro header", args, dir));
        }
    }
    return v;
}

std::string iso_time() {
    auto now = std::chrono::floor<std::chrono::seconds>(
        std::chrono::system_clock::now());
    return std::format("{:%FT%TZ}", now);
}

std::string json_list(const Strings &items) {
    std::string out = "[";
    for (std::size_t i = 0; i < items.size(); ++i) {
        out += (i ? ", " : "") + json::quote(items[i]);
    }
    return out + "]";
}

std::string generation_json(const Context &c, const std::string &interface_name) {
    std::ostringstream out;
    const auto &s = c.settings;
    out << "{\n  \"format\": " << kFormat
        << ",\n  \"generator\": {\"name\": \"cxx_make_module\", \"version\": "
        << json::quote(kVersion) << "},\n  \"created\": " << json::quote(iso_time())
        << ",\n  \"package\": {\"name\": " << json::quote(c.project.name)
        << ", \"version\": " << json::quote(c.project.version)
        << ", \"pkg-config\": " << json::quote(c.project.pkg_config)
        << ", \"origin\": " << json::quote(c.project.origin)
        << ", \"library-type\": " << json::quote(c.project.library_type)
        << ", \"library-dir\": " << json::quote(c.project.library_dir)
        << "},\n  \"module\": " << json::quote(c.facade.module_name)
        << ",\n  \"interface\": {\"path\": " << json::quote(interface_name)
        << ", \"sha256\": " << json::quote(hash(c.interface_text)) << "}"
        << ",\n  \"options\": {\"headers\": " << json_list(c.spec.headers);
    if (!s.excluded_headers.empty()) {
        out << ", \"exclude-headers\": " << json_list(s.excluded_headers);
    }
    out << ", \"prelude\": " << json_list(c.spec.prelude)
        << ", \"roots\": " << json_list(c.spec.roots)
        << ", \"namespaces\": " << json_list(s.filters.namespaces)
        << ", \"exclude\": " << json_list(s.filters.exclude)
        << ", \"private-namespaces\": " << json_list(s.filters.private_suffixes)
        << ", \"export-dependencies\": " << json_list(s.filters.export_dependencies)
        << ", \"macros\": " << json::quote(s.macros)
        << ", \"macro-prefixes\": " << json_list(s.macro_options.prefixes)
        << ", \"exclude-macros\": " << json_list(s.macro_options.exclude)
        << ", \"emit-macro-header\": "
        << (s.macro_options.emit_macro_header ? "true" : "false")
        << ", \"emit-compat-header\": "
        << (s.macro_options.emit_compat_header ? "true" : "false")
        << ", \"gcc14-unnamed-enums\": "
        << (s.gcc14_unnamed_enums ? "true" : "false")
        << ", \"disable-wrap-static\": " << (s.disable_wrap_static ? "true" : "false")
        << ", \"export-public-usings\": " << (s.export_public_usings ? "true" : "false")
        << ", \"recovered-operators\": " << json_list(c.recovered_operators)
        << ", \"std\": " << json::quote(s.standard)
        << ", \"compile-flags\": " << json_list(c.compile_flags)
        << ", \"link-flags\": " << json_list(c.link_flags) << "}"
        << ",\n  \"inputs\": {\"compiler\": {\"path\": "
        << json::quote(c.ast_compiler.path) << ", \"version\": "
        << json::quote(c.ast_compiler.version) << "}, \"pc-files\": [";
    for (std::size_t i = 0; i < c.project.pc_files.size(); ++i) {
        const auto &f = c.project.pc_files[i];
        std::error_code ec;
        out << (i ? ", " : "") << "{\"path\": " << json::quote(f)
            << ", \"sha256\": "
            << json::quote(fs::exists(f, ec) ? file_hash(f) : "") << "}";
    }
    out << "], \"headers\": [";
    for (std::size_t i = 0; i < c.project.headers.size(); ++i) {
        const auto &f = c.project.headers[i];
        out << (i ? ",\n    " : "\n    ") << "{\"path\": " << json::quote(f)
            << ", \"sha256\": " << json::quote(file_hash(f)) << "}";
    }
    out << "]},\n  \"ast\": {\"bytes\": " << c.dump.dump.bytes
        << ", \"max-depth\": " << c.dump.dump.max_depth
        << ", \"declarations\": " << c.dump.dump.declarations.size()
        << ", \"milliseconds\": " << static_cast<long>(c.dump.milliseconds)
        << ", \"method\": " << json::quote(c.ast.method)
        << ", \"requested\": " << json::quote(c.settings.ast_pch);
    if (!c.ast.fallback.empty()) {
        out << ", \"fallback\": " << json::quote(c.ast.fallback);
    }
    if (c.ast.candidates > 0) {
        out << ", \"prefix\": {\"candidates\": " << c.ast.candidates
            << ", \"precompiled\": " << c.ast.precompiled
            << ", \"files\": " << c.ast.files
            << ", \"pch\": " << json::quote(c.ast.pch)
            << ", \"analysis-milliseconds\": "
            << static_cast<long>(c.ast.analysis_ms)
            << ", \"pch-milliseconds\": " << static_cast<long>(c.ast.pch_ms)
            << ", \"locate-milliseconds\": "
            << static_cast<long>(c.ast.locate_ms)
            << ", \"check-milliseconds\": " << static_cast<long>(c.ast.check_ms)
            << ", \"shortened\": " << c.ast.shortened
            << ", \"dumps\": " << c.ast.dumps;
        if (c.ast.verified) {
            out << ", \"verified\": true, \"bytes\": " << c.ast.prefix_bytes;
        }
        if (!c.ast.prefix_header.empty()) {
            out << ", \"header\": " << json::quote(c.ast.prefix_header);
        }
        if (!c.ast.skipped.empty()) {
            out << ", \"skipped\": [";
            for (std::size_t i = 0; i < c.ast.skipped.size(); ++i) {
                out << (i ? ", " : "") << json::quote(c.ast.skipped[i]);
            }
            out << "]";
        }
        if (!c.ast.difference.empty()) {
            out << ", \"difference\": " << json::quote(c.ast.difference);
        }
        out << ", \"kept-out\": [";
        for (std::size_t i = 0; i < c.ast.kept_out.size(); ++i) {
            out << (i ? ", " : "") << json::quote(c.ast.kept_out[i]);
        }
        out << "]}";
    }
    out << "},\n  \"report\": " << c.facade.report();
    if (c.settings.macro_options.enabled()) {
        out << ",\n  \"macros\": "
            << macro::report_json(c.macros, c.facade.module_name);
    }
    if (c.comparison) {
        out << ",\n  \"comparison\": {\"reference\": "
            << json::quote(c.comparison->reference.string())
            << ", \"common\": " << c.comparison->common
            << ", \"only-generated\": " << json_list(c.comparison->only_generated)
            << ", \"only-reference\": " << json_list(c.comparison->only_reference)
            << "}";
    }
    out
        << ",\n  \"validation\": [";
    for (std::size_t i = 0; i < c.validations.size(); ++i) {
        const auto &v = c.validations[i];
        out << (i ? ",\n    " : "\n    ") << "{\"compiler\": "
            << json::quote(v.toolchain.path) << ", \"version\": "
            << json::quote(v.toolchain.version) << ", \"required\": "
            << (v.required ? "true" : "false") << ", \"ok\": "
            << (v.ok() ? "true" : "false") << ", \"steps\": [";
        for (std::size_t j = 0; j < v.steps.size(); ++j) {
            const auto &st = v.steps[j];
            out << (j ? ", " : "") << "{\"name\": " << json::quote(st.name)
                << ", \"ok\": " << (st.ok ? "true" : "false")
                << ", \"milliseconds\": " << static_cast<long>(st.ms);
            if (!st.ok) {
                out << ", \"exit-code\": " << st.exit_code;
                if (!st.diagnostics.empty()) {
                    out << ", \"diagnostics\": "
                        << json::quote(validation_excerpt(st.diagnostics));
                }
                if (!st.hint.empty()) {
                    out << ", \"hint\": " << json::quote(st.hint);
                }
            }
            out << '}';
        }
        out << "]}";
    }
    out << "\n  ]\n}\n";
    return out.str();
}

std::string pc_key(std::string_view module_name) {
    std::string key(module_name);
    std::ranges::replace(key, '.', '_');
    return key;
}

std::string package_dir_name(const Context &c) {
    if (!c.settings.name.empty()) {
        return c.settings.name;
    }
    return c.project.pkg_config.empty() ? c.project.name : c.project.pkg_config;
}

std::string complementary_pc(const Context &c) {
    const auto pkg = package_dir_name(c);
    const auto &m = c.facade.module_name;
    std::ostringstream out;
    out << "# Generated by cxx_make_module " << kVersion
        << ": C++ named module facade " << m << " for " << pkg << ".\n"
        << "# The package's own .pc files are not modified; this package "
           "adds the module\n# variables (see generation.json).\n"
        << "prefix=${pcfiledir}/..\n"
        << "cxx_modules_manifest=${prefix}/" << pkg << ".modules.json\n"
        << "cxx_module_dir=${prefix}/modules\n"
        << "cxx_modules=" << m << "\n"
        << "cxx_module_" << pc_key(m) << "=${cxx_module_dir}/" << m << ".cppm\n"
        << "cxx_module_generated=yes\n\n"
        << "Name: " << pkg << "-modules\n"
        << "Description: C++ named module " << m << " for " << pkg
        << " (generated facade)\n"
        << "Version: " << (c.project.version.empty() ? "0" : c.project.version)
        << "\n";
    // Require the conventional package when a consumer's pkg-config finds
    // it; a package reached only through extra search directories (a
    // private prefix) has its flags written here instead.
    const bool require = !c.project.pkg_config.empty() && c.project.default_search;
    if (require) {
        out << "Requires: " << c.project.pkg_config;
        if (!c.project.version.empty()) {
            out << " = " << c.project.version;
        }
        out << "\n";
    }
    Strings cflags, libs;
    if (!require) {
        cflags = c.project.cflags;
        if (cflags.empty()) {
            for (const auto &d : c.project.include_dirs) {
                cflags.push_back("-I" + d);
            }
        }
    }
    if (!c.macro_header_text.empty() || !c.compat_header_text.empty()) {
        cflags.push_back("-isystem");
        cflags.push_back("${prefix}/include");
    }
    append(cflags, c.settings.cflags);
    for (const auto &l : c.link_flags) {
        // With Requires, only what the conventional package does not provide.
        if (!require || std::ranges::find(c.project.libs, l) == c.project.libs.end()) {
            libs.push_back(l);
        }
    }
    auto line = [](const Strings &items) {
        std::string s;
        for (const auto &i : items) {
            s += " " + i;
        }
        return s;
    };
    out << "Cflags:" << line(cflags) << "\nLibs:" << line(libs) << "\n";
    return out.str();
}

std::string manifest_json(const Context &c) {
    const auto pkg = package_dir_name(c);
    const auto &m = c.facade.module_name;
    std::ostringstream out;
    out << "{\n  \"version\": 1,\n  \"revision\": 1,\n  \"modules\": [\n    {\n"
        << "      \"logical-name\": " << json::quote(m) << ",\n"
        << "      \"source-path\": " << json::quote("modules/" + m + ".cppm") << ",\n"
        << "      \"is-interface\": true,\n      \"is-std-library\": false,\n"
        << "      \"local-arguments\": {\"include-directories\": "
        << json_list(c.project.include_dirs) << "},\n"
        << "      \"_cxx_execute\": {\"pkg-config\": " << json::quote(pkg + "-modules")
        << ", \"package\": " << json::quote(c.project.pkg_config)
        << ", \"imports\": [], \"generated\": true";
    if (!c.macro_header_text.empty() || !c.compat_header_text.empty()) {
        Strings inc_files;
        if (!c.macro_header_text.empty()) {
            inc_files.push_back("include/" + m + ".inc");
        }
        if (!c.compat_header_text.empty()) {
            inc_files.push_back("include/" + m + "-compat.inc");
        }
        out << ", \"macro-headers\": " << json_list(inc_files);
    }
    out << "}\n    }\n  ],\n"
        << "  \"_cxx_execute\": {\"manifest-version\": 1, \"package-version\": "
        << json::quote(c.project.version) << ", \"generator\": "
        << json::quote("cxx_make_module " + std::string(kVersion))
        << ", \"link-note\": \"Link with pkg-config --libs " << pkg
        << "-modules; compile the interface with your own compiler and flags "
           "(no BMI is distributed).\"}\n}\n";
    return out.str();
}

// Writes the package's files into dir (which exists and is private).
void write_package(const Context &c, const fs::path &dir) {
    const auto pkg = package_dir_name(c);
    const auto &m = c.facade.module_name;
    fs::create_directories(dir / "modules");
    fs::create_directories(dir / "pkgconfig");
    write_file(dir / "modules" / (m + ".cppm"), c.interface_text);
    if (!c.macro_header_text.empty() || !c.compat_header_text.empty()) {
        fs::create_directories(dir / "include");
        if (!c.macro_header_text.empty()) {
            write_file(dir / "include" / (m + ".inc"), c.macro_header_text);
        }
        if (!c.compat_header_text.empty()) {
            write_file(dir / "include" / (m + "-compat.inc"),
                       c.compat_header_text);
        }
    }
    write_file(dir / (pkg + ".modules.json"), manifest_json(c));
    write_file(dir / "pkgconfig" / (pkg + "-modules.pc"), complementary_pc(c));
    write_file(dir / "generation.json", generation_json(c, "modules/" + m + ".cppm"));
}

void fsync_path(const fs::path &path) {
    Fd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY));
    if (fd.value >= 0) {
        ::fsync(fd.value);
    }
}

// Replaces registry/<name> by `staged` atomically: readers see the old
// package or the new one, never a mixture. Returns the replaced copy's
// path (to remove), empty when there was none.
fs::path swap_into_place(const fs::path &staged, const fs::path &final_dir) {
    std::error_code ec;
    if (!fs::exists(final_dir, ec)) {
        if (::rename(staged.c_str(), final_dir.c_str()) != 0) {
            throw Error("cannot publish " + final_dir.string() + ": " +
                        std::strerror(errno));
        }
        return {};
    }
#ifdef RENAME_EXCHANGE
    if (::renameat2(AT_FDCWD, staged.c_str(), AT_FDCWD, final_dir.c_str(),
                    RENAME_EXCHANGE) == 0) {
        return staged; // now holds the previous package
    }
#endif
    // Without an exchange: move the old one aside first (a reader can find
    // no package for that instant, never a partial one).
    auto aside = final_dir.parent_path() /
                 (".old-" + final_dir.filename().string() + "-" +
                  std::to_string(::getpid()));
    if (::rename(final_dir.c_str(), aside.c_str()) != 0 ||
        ::rename(staged.c_str(), final_dir.c_str()) != 0) {
        throw Error("cannot publish " + final_dir.string() + ": " +
                    std::strerror(errno));
    }
    return aside;
}

void prepare_registry(const fs::path &root) {
    // ~/.local/share may be shared-readable; the launcher's own
    // directories are private.
    fs::create_directories(root.parent_path().parent_path());
    private_dir(root.parent_path());
    private_dir(root);
    require_safe_ancestors(root);
}

int publish(Context &c, const fs::path &staged_interface_dir, std::ostream &out) {
    (void)staged_interface_dir;
    const auto root = packages_root();
    prepare_registry(root);
    const auto name = package_dir_name(c);
    check_component(name, "package name");
    Lock lock(root / (".lock-" + name));
    std::string pattern = (root / ".staging-XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr) {
        throw Error("cannot create staging directory in " + root.string());
    }
    const fs::path staged = pattern;
    struct Cleanup {
        fs::path path;
        ~Cleanup() {
            std::error_code ec;
            if (!path.empty()) {
                fs::remove_all(path, ec);
            }
        }
    } cleanup{staged};
    write_package(c, staged);
    fsync_path(staged);
    const auto final_dir = root / name;
    auto previous = swap_into_place(staged, final_dir);
    cleanup.path = previous;
    fsync_path(root);
    out << "Published " << c.facade.module_name << " (" << name << " "
        << c.project.version << ") in " << final_dir.string() << "\n";
    return 0;
}

std::string choose_compiler_for_gcc() {
    for (const auto *name : {"g++-15", "g++-14", "g++"}) {
        auto t = identify(name);
        if (!t.path.empty() && t.family == "gcc" && gcc_major(t) >= 14) {
            return t.path;
        }
    }
    return {};
}

// A cheap fingerprint of a source tree: every file's relative path, size
// and modification time. Repository metadata and CMake build directories
// inside the tree are skipped.
std::string tree_fingerprint(const fs::path &root) {
    std::vector<std::string> entries;
    std::error_code ec;
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const auto &path = it->path();
        if (it->is_directory(ec)) {
            if (path.filename() == ".git" || fs::exists(path / "CMakeCache.txt", ec)) {
                it.disable_recursion_pending();
            }
            continue;
        }
        struct stat st{};
        if (::lstat(path.c_str(), &st) != 0) {
            continue;
        }
        entries.push_back(path.lexically_relative(root).string() + '\0' +
                          std::to_string(st.st_size) + '\0' +
                          std::to_string(st.st_mtim.tv_sec) + '.' +
                          std::to_string(st.st_mtim.tv_nsec));
    }
    if (ec) {
        throw Error("cannot read the source tree " + root.string() + ": " + ec.message(), 2);
    }
    std::ranges::sort(entries);
    return hash(pack(entries));
}

std::string cmake_executable() {
    try {
        return find_executable("cmake");
    } catch (const Error &) {
        throw Error("cmake is not installed (needed by --build-install)", 2);
    }
}

// Configures, builds and installs a CMake source tree into a private
// prefix of the registry, keyed by everything that affects the result.
// The source tree is only read (out-of-source build); the installation is
// renamed into place once complete.
fs::path build_install(const Settings &s, std::ostream &err) {
    const auto source = cxx::absolute(s.path);
    std::error_code ec;
    if (!fs::exists(source / "CMakeLists.txt", ec)) {
        throw Error("--build-install needs a CMake source tree (no " +
                        (source / "CMakeLists.txt").string() + ")",
                    2);
    }
    const auto cmake = cmake_executable();
    std::string compiler;
    if (!s.build_compiler.empty()) {
        compiler = find_executable(s.build_compiler);
    }
    Strings key_fields{source.string(), tree_fingerprint(source), compiler, s.standard};
    append(key_fields, s.cmake_args);
    const auto key = hash(pack(key_fields)).substr(0, 16);
    auto name = source.filename().string();
    check_component(name, "source directory name");
    const auto root = packages_root();
    prepare_registry(root);
    private_dir(root / ".prefix");
    private_dir(root / ".build");
    const auto prefix = root / ".prefix" / (name + "-" + key);
    Lock lock(root / (".lock-build-" + name + "-" + key));
    if (fs::exists(prefix, ec)) {
        err << "cxx_make_module: reusing the private installation " << prefix.string()
            << "\n";
        return prefix;
    }
    const auto build = root / ".build" / (name + "-" + key);
    const auto staging = root / ".prefix" / (".staging-" + name + "-" + key);
    fs::remove_all(staging, ec);
    Strings configure{cmake, "-S", source.string(), "-B", build.string(),
                      "-DCMAKE_BUILD_TYPE=Release",
                      "-DCMAKE_INSTALL_PREFIX=" + prefix.string()};
    try {
        find_executable("ninja");
        append(configure, {"-G", "Ninja"});
    } catch (const Error &) {
    }
    if (!compiler.empty()) {
        configure.push_back("-DCMAKE_CXX_COMPILER=" + compiler);
    }
    if (auto digits = s.standard.find_first_of("0123456789"); digits != std::string::npos) {
        configure.push_back("-DCMAKE_CXX_STANDARD=" + s.standard.substr(digits));
    }
    append(configure, s.cmake_args);
    auto step = [&](const std::string &what, const Strings &args) {
        err << "cxx_make_module: " << what << "\n";
        auto r = process(ProcessSpec{args, {}, true});
        if (r.code != 0) {
            err << excerpt(r.output, 60);
            throw Error(what + " failed (" + build.string() + ")", 1);
        }
    };
    step("configuring " + source.string(), configure);
    step("building", {cmake, "--build", build.string(), "--parallel"});
    step("installing into " + prefix.string(),
         {cmake, "--install", build.string(), "--prefix", staging.string()});
    if (::rename(staging.c_str(), prefix.c_str()) != 0) {
        throw Error("cannot move the installation into place: " + prefix.string());
    }
    if (!s.keep_build) {
        fs::remove_all(build, ec);
    }
    return prefix;
}

// The names the facade exports against those of an existing interface
// (a hand-written module), both from Clang's AST: an informative coverage
// report, recorded in generation.json.
void compare(Context &c, const fs::path &scratch, std::ostream &err) {
    Context::Comparison result;
    result.reference = cxx::absolute(c.settings.compare);
    std::error_code ec;
    if (!fs::is_regular_file(result.reference, ec)) {
        throw Error("--compare: no file " + result.reference.string(), 2);
    }
    ast::DumpRequest request;
    request.command = {c.ast_compiler.path, "-std=" + c.settings.standard};
    append(request.command, c.compile_flags);
    append(request.command, {"-x", "c++-module"});
    request.source = result.reference;
    request.scratch = scratch;
    auto dump = ast::dump_translation_unit(request);
    if (dump.process.code != 0) {
        err << excerpt(dump.process.stderr_output, 40);
        throw Error("--compare: " + result.reference.string() +
                        " does not compile with the package's flags",
                    1);
    }
    auto reference = facade::interface_exports(dump.dump, result.reference);
    auto generated = facade::exported_names(c.facade);
    std::ranges::set_difference(generated, reference,
                                std::back_inserter(result.only_generated));
    std::ranges::set_difference(reference, generated,
                                std::back_inserter(result.only_reference));
    result.common = generated.size() - result.only_generated.size();
    err << "cxx_make_module: compared with " << result.reference.string() << ": "
        << result.common << " names in both, " << result.only_generated.size()
        << " only generated, " << result.only_reference.size()
        << " only in the reference\n";
    auto show = [&](const char *what, const Strings &names) {
        for (std::size_t i = 0; i < names.size() && i < 20; ++i) {
            err << "  " << what << ": " << names[i] << "\n";
        }
        if (names.size() > 20) {
            err << "  ... " << names.size() - 20 << " more in generation.json\n";
        }
    };
    show("only generated", result.only_generated);
    show("only in the reference", result.only_reference);
    c.comparison = std::move(result);
}

int generate(Context &c, std::ostream &out, std::ostream &err) {
    auto &s = c.settings;
    if (s.build_install) {
        s.path = build_install(s, err);
    }
    TempDir scratch(fs::temp_directory_path());
    if (!s.cmake_package.empty()) {
        inspect::CMakeRequest request;
        request.package = s.cmake_package;
        request.target = s.cmake_target;
        if (!s.path.empty()) {
            request.prefix_path.push_back(cxx::absolute(s.path).string());
        }
        request.scratch = scratch.path;
        c.project = inspect::inspect_cmake_package(request);
    } else {
        inspect::Request request{s.path, s.package, s.pkg_config_path};
        c.project = inspect::inspect(request);
    }
    if (s.inspect_only) {
        out << c.project.json();
        return 0;
    }
    if (c.project.origin == "source-tree") {
        throw Error("no installed package under " + s.path.string() + ": " +
                        c.project.notes.back(),
                    2);
    }
    c.ast_compiler = identify(s.compiler);
    if (c.ast_compiler.path.empty()) {
        throw Error("compiler not found: " + s.compiler +
                        " (the AST is read with Clang: pass --compiler)",
                    2);
    }
    if (c.ast_compiler.family != "clang") {
        throw Error(s.compiler + " is not Clang: declarations are read from "
                                 "Clang's AST (pass --compiler=clang++)",
                    2);
    }
    if (!c.project.modules.empty() && !s.force) {
        std::string list;
        for (const auto &m : c.project.modules) {
            list += "\n  " + m.name + ": " + m.source + " (" + m.origin + ")";
        }
        throw Error("the package already announces module interfaces:" + list +
                        "\nuse them, or pass --force to generate a facade anyway",
                    2);
    }
    // --name overrides the inferred package name (e.g. a standalone header
    // whose stem is "allheaders") and defaults the module name unless --module
    // was given explicitly.
    const auto discovered_name = c.project.name;
    if (!s.name.empty()) {
        check_component(s.name, "name");
        c.project.name = s.name;
    }
    // Headers: explicit, the umbrella header, or every public header.
    c.spec.module_name = s.module_name.empty()
                             ? sanitize_module(c.project.name)
                             : s.module_name;
    std::set<fs::path> excluded_paths;
    for (const auto &header : s.excluded_headers) {
        const auto path = fs::path(header_path(header)).lexically_normal();
        excluded_paths.insert(path);
        if (path.is_absolute()) {
            const auto spelling = inspect::header_spelling(path, c.project.include_dirs);
            if (!spelling.empty()) {
                excluded_paths.emplace(header_path(spelling));
            }
        }
    }
    auto selected = [&](std::string_view spelling) {
        const auto path = fs::path(header_path(spelling)).lexically_normal();
        return !excluded_paths.contains(path) &&
               !excluded_paths.contains(path.filename());
    };
    auto add_header = [&](std::string spelling) {
        if (!spelling.empty() && selected(spelling)) {
            c.spec.headers.push_back(std::move(spelling));
        }
    };
    if (!s.headers.empty()) {
        for (const auto &h : s.headers) {
            if (h.starts_with('<') || h.starts_with('"')) {
                add_header(h);
            } else {
                auto spelling = inspect::header_spelling(cxx::absolute(h),
                                                         c.project.include_dirs);
                add_header(spelling.empty() ? "<" + h + ">" : std::move(spelling));
            }
        }
    } else if (auto umbrella = std::ranges::find_if(c.project.umbrella, selected);
               umbrella != c.project.umbrella.end()) {
        add_header(*umbrella);
    } else {
        for (const auto &h : c.project.headers) {
            add_header(inspect::header_spelling(h, c.project.include_dirs));
        }
    }
    if (c.spec.headers.empty()) {
        if (!excluded_paths.empty()) {
            throw Error("no header to build the facade from after applying header exclusions", 2);
        }
        throw Error("no header to build the facade from (pass --header)", 2);
    }
    c.spec.prelude = s.prelude;
    c.spec.filters = s.filters;
    c.spec.gcc14_unnamed_enums = s.gcc14_unnamed_enums;
    c.spec.export_public_usings = s.export_public_usings;
    // Consumer flags: the package's metadata, never its private build flags.
    for (const auto &f : c.project.cflags) {
        c.compile_flags.push_back(f);
    }
    if (c.project.pkg_config.empty()) {
        for (const auto &d : c.project.include_dirs) {
            c.compile_flags.push_back("-I" + d);
        }
    }
    append(c.compile_flags, s.cflags);
    // The package's headers: its include directories, or the listed
    // headers' directories when the include directory is shared.
    std::set<std::string> roots;
    for (const auto &d : c.project.include_dirs) {
        if (inspect::package_include_dir(d, discovered_name)) {
            roots.insert(d);
        }
    }
    if (roots.empty()) {
        for (const auto &h : c.project.headers) {
            roots.insert(fs::path(h).parent_path().string());
        }
    }
    if (roots.empty() || !s.headers.empty()) {
        // Explicit headers can use an include path from Requires, a sysroot,
        // or the compiler's multiarch directories. Resolve the selected
        // files without marking all search directories as package-owned.
        Strings command{c.ast_compiler.path, "-std=" + s.standard};
        append(command, c.compile_flags);
        append(command, {"-E", "-v", "-x", "c++", "/dev/null"});
        const auto search = process(ProcessSpec{command, {}, false});
        Strings search_dirs;
        std::istringstream lines(search.stderr_output);
        bool in_search = false;
        for (std::string line; std::getline(lines, line);) {
            if (line.find("search starts here:") != std::string::npos) {
                in_search = true;
            } else if (line.find("End of search list.") != std::string::npos) {
                break;
            } else if (in_search) {
                search_dirs.push_back(trim(line));
            }
        }
        for (const auto &spelled : c.spec.headers) {
            const fs::path relative(header_path(spelled));
            if (relative.empty()) {
                continue;
            }
            auto add_root = [&](const fs::path &candidate) {
                std::error_code ec;
                if (!fs::is_regular_file(candidate, ec)) {
                    return false;
                }
                const auto resolved = fs::canonical(candidate, ec);
                const auto &path = ec ? candidate : resolved;
                if (std::ranges::none_of(roots, [&](const std::string &root) {
                        return within(path, root);
                    })) {
                    // A directly named top-level system header does not own
                    // its entire shared include directory.
                    const auto dir = path.parent_path();
                    roots.insert((dir == "/usr/include" ||
                                  dir == "/usr/local/include" ? path : dir).string());
                }
                return true;
            };
            if (relative.is_absolute()) {
                add_root(relative);
            } else {
                for (const auto &dir : search_dirs) {
                    if (add_root(fs::path(dir) / relative)) {
                        break;
                    }
                }
            }
        }
    }
    c.spec.roots.assign(roots.begin(), roots.end());
    c.link_flags = c.project.libs;
    append(c.link_flags, s.libs);
    if (!c.project.library_dir.empty() && !c.project.library_dir_is_default &&
        (c.project.library_type == "shared" || c.project.library_type == "both")) {
        c.link_flags.push_back("-Wl,-rpath," + c.project.library_dir);
    }

    // The AST of a unit including the headers, read while Clang writes it.
    extract(c, scratch.path, err);
    if (s.macro_options.enabled()) {
        macro::Request mreq;
        mreq.discovery_command = {c.ast_compiler.path,
                                  "-std=" + c.settings.standard};
        append(mreq.discovery_command, c.compile_flags);
        if (c.ast.method == "precompiled-prefix" &&
            !c.ast.probe_command.empty()) {
            mreq.probe_command = c.ast.probe_command;
            mreq.probe_uses_pch = true;
            std::string headers_only;
            for (const auto &h : c.spec.headers) {
                headers_only += "#include " + h + "\n";
            }
            mreq.probe_unit_source = std::move(headers_only);
        } else {
            mreq.probe_command = mreq.discovery_command;
            mreq.probe_uses_pch = false;
        }
        mreq.unit_source = header_unit(c);
        mreq.scratch = scratch.path / "macro-probe";
        mreq.options = s.macro_options;
        mreq.owned = [&](const std::string &file) {
            std::error_code ec;
            auto canon = fs::weakly_canonical(file, ec);
            auto p = ec ? file : canon.string();
            for (const auto &root : c.spec.roots) {
                std::string r = root;
                while (r.size() > 1 && r.back() == '/') {
                    r.pop_back();
                }
                if (p == r ||
                    (p.starts_with(r) && p.size() > r.size() &&
                     p[r.size()] == '/')) {
                    return true;
                }
            }
            return false;
        };
        for (const auto &ns : c.facade.namespaces) {
            if (ns.path.empty()) {
                for (const auto &e : ns.entries) {
                    mreq.existing_global_names.insert(e.name);
                }
            }
        }
        c.macros = macro::extract(mreq);
        if (s.macro_options.emit_macro_header) {
            c.macro_header_text = macro::format_macro_header(
                c.facade.module_name, c.macros.macro_header_defs, false);
        }
        if (s.macro_options.emit_compat_header) {
            c.compat_header_text = macro::format_macro_header(
                c.facade.module_name, c.macros.compat_header_defs, true);
        }
    }
    const std::string macro_section =
        macro::module_sections(c.facade.module_name, c.macros);
    std::ostringstream header;
    header << "Generated by cxx_make_module " << kVersion << " (experimental): "
           << "named module facade for " << c.project.name
           << (c.project.version.empty() ? "" : " " + c.project.version) << ".\n"
           << "Do not edit; regenerate. The headers stay the only "
              "declarations: the module\n"
           << "re-exports their names (" << c.facade.exported()
           << "), see generation.json for what is not\n"
           << "exported and why.";
    if (c.macros.exported_count() > 0) {
        header << " Exported " << c.macros.exported_count()
               << " adapted macro(s) (" << c.macros.module_constants.size()
               << " constants, " << c.macros.module_strings.size()
               << " strings, " << c.macros.module_types.size() << " types).";
    } else {
        header << " Macros are not exported by named modules.";
    }
    const auto [operator_bridge, operator_exports] = opencv_operators(c);
    c.interface_text = c.facade.interface_unit(c.spec, header.str(), macro_section,
                                               operator_bridge) + operator_exports;
    if (!s.compare.empty()) {
        compare(c, scratch.path, err);
    }
    if (c.facade.exported() == 0 && c.macros.exported_count() == 0) {
        err << "cxx_make_module: no name to export";
        if (!c.facade.exclusions.empty()) {
            err << " (" << c.facade.exclusions.size()
                << " declarations excluded, e.g. "
                << c.facade.exclusions.front().name << ": "
                << c.facade.exclusions.front().reason << ")";
        }
        err << "\n";
        return 1;
    }

    // Validation in the scratch directory, from the interface as written.
    auto interface = scratch.path / (c.facade.module_name + ".cppm");
    write_file(interface, c.interface_text);
    bool valid = true;
    if (!s.no_validate) {
        Strings compilers = s.validate;
        if (compilers.empty()) {
            compilers.push_back(c.ast_compiler.path);
            if (auto gcc = choose_compiler_for_gcc(); !gcc.empty()) {
                compilers.push_back(gcc);
            }
        }
        for (std::size_t i = 0; i < compilers.size(); ++i) {
            auto t = identify(compilers[i]);
            if (t.path.empty()) {
                throw Error("compiler not found: " + compilers[i], 2);
            }
            bool required = s.require_all || i == 0 || !s.validate.empty();
            c.validations.push_back(validate(c, t, required, interface, scratch.path));
            const auto &v = c.validations.back();
            err << "cxx_make_module: " << (v.ok() ? "valid" : "INVALID")
                << " with " << t.path << (required ? "" : " (informative)") << "\n";
            for (const auto &st : v.steps) {
                if (!st.ok) {
                    err << "  " << st.name << " failed (exit status "
                        << st.exit_code << "):\n"
                        << validation_excerpt(st.diagnostics);
                    if (!st.hint.empty()) {
                        err << "  " << st.hint << "\n";
                    }
                }
            }
            if (!v.ok() && required) {
                valid = false;
            }
        }
    }
    err << "cxx_make_module: " << c.facade.module_name << ": "
        << c.facade.exported() << " names exported, "
        << c.facade.exclusions.size() << " excluded";
    if (s.macro_options.enabled()) {
        err << ", " << c.macros.exported_count() << " macros exported";
        if (!c.macro_header_text.empty()) {
            err << ", " << c.macros.macro_header_defs.size() << " in .inc";
        }
        if (!c.compat_header_text.empty()) {
            err << ", " << c.macros.compat_header_defs.size()
                << " in -compat.inc";
        }
    }
    err << " (AST "
        << c.dump.dump.bytes / (1024 * 1024) << " MB in "
        << static_cast<long>(c.dump.milliseconds) << " ms";
    if (c.ast.method == "precompiled-prefix" || c.ast.verified) {
        err << ", " << c.ast.precompiled << " of " << c.ast.candidates
            << " external headers precompiled, PCH " << c.ast.pch;
        if (c.ast.verified) {
            err << "; verified against the whole unit ("
                << c.ast.prefix_bytes / (1024 * 1024) << " MB with the prefix)";
        }
    } else if (!c.ast.fallback.empty() && c.settings.ast_pch != "off") {
        err << "; whole unit: " << c.ast.fallback;
    }
    err << ")\n";
    if (s.print) {
        out << c.interface_text;
    }
    if (!valid) {
        err << "cxx_make_module: validation failed; nothing published\n";
        if (!s.output.empty()) {
            // The rejected attempt, for inspection, next to the output.
            const auto rejected = s.output / ".rejected";
            write_package(c, rejected);
            std::ostringstream log;
            for (const auto &v : c.validations) {
                for (const auto &st : v.steps) {
                    if (!st.ok) {
                        log << v.toolchain.path << " | " << st.name
                            << " | exit status " << st.exit_code << '\n'
                            << st.diagnostics << '\n';
                    }
                }
            }
            const auto log_path = rejected / "validation.log";
            write_file(log_path, log.str());
            err << "cxx_make_module: full validation diagnostics in "
                << log_path.string() << '\n';
        }
        return 1;
    }
    if (!s.output.empty()) {
        fs::create_directories(s.output);
        write_package(c, s.output);
        out << "Wrote " << (s.output / "modules" / (c.facade.module_name + ".cppm")).string()
            << "\n";
    }
    if (s.publish) {
        return publish(c, scratch.path, out);
    }
    if (s.output.empty() && !s.print) {
        out << c.interface_text;
    }
    return 0;
}

} // namespace

fs::path packages_root() {
    return xdg("XDG_DATA_HOME", ".local/share") / "cxx_execute" / "packages";
}

std::string usage() {
    return R"(usage: cxx_make_module [options] PATH | --package=NAME

Generates a C++ named module facade (global module fragment including the
headers, export-using of their names) for an installed library, read from
Clang's AST. PATH is an installation prefix, a .pc file, an include
directory or a header.

  --package=NAME          pkg-config package (or one of several under PATH)
  --name=NAME             override the generated package/artifact name and
                          default module name (useful for standalone headers)
  --module=NAME           module name (default: --name or the package name)
  --macros=MODE           extract and adapt macros via Clang AST: none
                          (default), constants, types, or constants,types
  --macro-prefix=PREFIX   select only macros starting with PREFIX (repeatable)
  --exclude-macro=NAME    exclude macro NAME from conversion/public .inc
  --emit-macro-header     emit include/<module>.inc with preprocessor-only
                          macros and transitive dependencies (-isystem in .pc)
  --emit-compat-header    emit include/<module>-compat.inc with original
                          package macros (-isystem in .pc)
  --gcc14-unnamed-enums   emit a GCC < 15 workaround for enumerators of
                          unnamed unscoped enums (inline namespace constexpr)
  --disable-wrap-static    omit wrappers for OpenCV's static operators
  --header=H              header to include (repeatable; default: the
                          umbrella header, else every public header)
  --exclude-header=H      skip a direct header by path or basename (repeatable)
  --exclude-headers=H1,H2 skip a comma-separated list of direct headers
  --prelude=LINE          preprocessor line before the includes
  --namespace=NS          export only names inside NS (repeatable)
  --exclude=NAME          never export NAME or names inside it
  --private-namespace=S   another implementation-namespace suffix
  --export-dependency=N   re-export a dependency's name N
  --export-public-usings  expose owned declarations named by public using-declarations,
                          including targets in implementation namespaces
  --cflag=F, --lib=F      extra compile / link flags
  --pkg-config-path=DIR   extra PKG_CONFIG_PATH entry
  --compiler=C            Clang driver for the AST (default clang++)
  --std=STD               language standard (default c++23)
  --validate=C1,C2        compilers that validate the interface (default:
                          the AST compiler, required, and GCC 14+ when
                          installed, informative)
  --require-all           every validating compiler must succeed
  --no-validate           skip validation (not with --publish)
  --output=DIR            write the package files to DIR
  --publish               publish into the registry ()" +
           std::string("$XDG_DATA_HOME/cxx_execute/packages") + R"()
  --print                 print the interface
  --inspect               print what was found about the package (JSON)
  --force                 generate even if the package announces modules
  --ast-pch=MODE          how declarations are read: auto (default) leaves
                          the external headers out of the AST through a
                          precompiled prefix when that provably reads the
                          same unit, else dumps it whole; on (error instead
                          of the fallback), off, verify (both, compared)
  --compare=FILE.cppm     compare the exported names with an existing
                          interface (e.g. a hand-written module); reported
                          and recorded in generation.json

Explicit CMake operations (they run CMake; discovery alone never does):
  --cmake-package=NAME    evaluate find_package(NAME CONFIG) in a throwaway
                          consumer project (PATH, if given, is the prefix)
  --cmake-target=T        the imported target to use (default: the only one
                          in the package's namespace)
  --build-install         configure, build and install the CMake source
                          tree PATH into a private prefix of the registry
                          (out-of-source; the tree is only read)
  --cmake-arg=ARG         extra argument for that configuration
  --build-compiler=C      CMAKE_CXX_COMPILER for that build
  --keep-build            keep its build directory
)";
}

int main(const Strings &args, std::ostream &out, std::ostream &err) {
    try {
        Context c;
        c.settings = parse(args);
        return generate(c, out, err);
    } catch (const Error &e) {
        if (e.code == 0) {
            out << e.what();
            return 0;
        }
        err << "cxx_make_module: " << e.what() << "\n";
        return e.code == 0 ? 1 : e.code;
    }
}

} // namespace cxx::modgen
