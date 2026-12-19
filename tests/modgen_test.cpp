// Unit tests of the module facade generator: the streaming reader of
// Clang's JSON AST dump (location state, skipping, escapes, depth, errors)
// and the export rules, on synthetic dumps. No compiler is run here.
#include "clang_ast.hpp"
#include "macro_extract.hpp"
#include "module_facade.hpp"
#include "project_inspect.hpp"
#include <algorithm>
#include <iostream>

namespace {
using namespace cxx;

int failures = 0;

void check(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << "\n";
        ++failures;
    }
}

template <class F> bool throws(F &&f) {
    try {
        f();
    } catch (const Error &) {
        return true;
    }
    return false;
}

// A declaration object as Clang writes it; loc/extra are JSON fragments.
std::string decl(const std::string &id, const std::string &kind,
                 const std::string &name, const std::string &loc,
                 const std::string &extra = {}, const std::string &inner = {}) {
    std::string s = "{\"id\": \"" + id + "\", \"kind\": \"" + kind +
                    "\", \"loc\": " + loc + ", \"range\": {\"begin\": {}, "
                    "\"end\": {}}";
    if (!name.empty()) {
        s += ", \"name\": \"" + name + "\"";
    }
    if (!extra.empty()) {
        s += ", " + extra;
    }
    if (!inner.empty()) {
        s += ", \"inner\": [" + inner + "]";
    }
    return s + "}";
}

std::string loc(const std::string &file, int line) {
    std::string s = "{\"offset\": 1";
    if (!file.empty()) {
        s += ", \"file\": \"" + file + "\"";
    }
    return s + ", \"line\": " + std::to_string(line) + ", \"col\": 1}";
}

std::string tu(const std::string &inner) {
    return decl("0x1", "TranslationUnitDecl", "", "{}", {}, inner);
}

const ast::Declaration *find(const ast::Dump &d, const std::string &name) {
    for (const auto &x : d.declarations) {
        if (x.name == name) {
            return &x;
        }
    }
    return nullptr;
}

void test_location_state() {
    // "file" appears only when it changes, also inside skipped subtrees;
    // includedFrom does not change it.
    auto text = tu(
        decl("0x2", "CXXRecordDecl", "a", loc("/lib/a.hpp", 3),
             "\"completeDefinition\": true",
             decl("0x3", "FieldDecl", "x",
                  "{\"offset\": 9, \"file\": \"/other/b.hpp\", \"line\": 7, "
                  "\"includedFrom\": {\"file\": \"/lib/a.hpp\"}}")) +
        "," + decl("0x4", "FunctionDecl", "f", "{\"offset\": 20, \"line\": 9}") +
        "," +
        decl("0x5", "FunctionDecl", "g",
             "{\"spellingLoc\": {\"offset\": 1, \"file\": \"/lib/m.hpp\", "
             "\"line\": 2}, \"expansionLoc\": {\"offset\": 30, \"file\": "
             "\"/lib/a.hpp\", \"line\": 12}}") +
        "," + decl("0x6", "FunctionDecl", "h", "{\"offset\": 40}"));
    auto d = ast::read_dump(text);
    auto *a = find(d, "a");
    auto *f = find(d, "f");
    auto *g = find(d, "g");
    auto *h = find(d, "h");
    check(a && a->file == "/lib/a.hpp" && a->line == 3, "first location");
    check(f && f->file == "/other/b.hpp" && f->line == 9,
          "file state follows a skipped member's location");
    check(g && g->file == "/lib/a.hpp" && g->line == 12,
          "macro expansion location wins");
    check(h && h->file == "/lib/a.hpp" && h->line == 12,
          "state after an expansion location");
    check(find(d, "x") == nullptr, "members are not namespace-scope");
}

void test_chunks_and_escapes() {
    auto text = tu(decl("0x2", "FunctionDecl", "operator\\\"\\\"_q\\u00e9\\ud83d\\ude00",
                        loc("/lib/a.hpp", 1), "\"type\": {\"qualType\": \"int (\\\\n)\"}"));
    // One byte per chunk: tokens split everywhere.
    std::size_t i = 0;
    std::string byte;
    auto d = ast::read_dump([&](std::string_view &chunk) {
        if (i >= text.size()) {
            return false;
        }
        byte.assign(1, text[i++]);
        chunk = byte;
        return true;
    });
    check(d.declarations.size() == 1 &&
              d.declarations[0].name == "operator\"\"_q\xc3\xa9\xf0\x9f\x98\x80",
          "escapes and surrogate pairs across chunks");
    check(d.declarations[0].type == "int (\\n)", "nested member string");
    check(d.bytes == text.size(), "byte count");
}

void test_depth_and_roots() {
    // Deeper than the DOM parser's limit of 64, in a skipped value.
    std::string deep;
    for (int i = 0; i < 300; ++i) {
        deep += "{\"a\": [";
    }
    for (int i = 0; i < 300; ++i) {
        deep += "]}";
    }
    auto text = tu(decl("0x2", "VarDecl", "v", loc("/lib/a.hpp", 1),
                        "\"x\": " + deep)) +
                "\n" + decl("0x9", "NamespaceDecl", "n", loc("/lib/b.hpp", 2), {},
                             decl("0xa", "FunctionDecl", "k", loc("", 3)));
    auto d = ast::read_dump(text);
    check(d.max_depth > 300, "depth measured");
    auto *k = find(d, "k");
    check(k && k->scope == Strings{"n"} && k->file == "/lib/b.hpp",
          "concatenated roots (ast-dump-filter form)");
}

void test_errors() {
    check(throws([] { ast::read_dump(""); }), "empty dump");
    check(throws([] { ast::read_dump("{\"id\": \"1\""); }), "truncated");
    check(throws([] { ast::read_dump("{\"id\": 1 2}"); }), "garbage");
    check(throws([] { ast::read_dump(tu("{\"name\": \"\\ud800x\"}")); }),
          "unpaired surrogate");
    check(throws([] { ast::read_dump(tu("{\"name\": \"x\"}")); }),
          "declaration without kind");
}

// A dump of a small package under /pkg/include and a dependency under
// /dep/include.
std::string package_dump() {
    auto L = [](int line) { return loc("/pkg/include/fx/fx.hpp", line); };
    auto D = [](int line) { return loc("/dep/include/dep.hpp", line); };
    std::string fx_inner =
        decl("0x10", "NamespaceDecl", "v1", L(5), "\"isInline\": true",
             decl("0x11", "CXXRecordDecl", "point", L(6),
                  "\"completeDefinition\": true") +
                 "," +
                 decl("0x12", "EnumDecl", "color", L(7), {},
                      decl("0x13", "EnumConstantDecl", "red", L(7)) + "," +
                          decl("0x14", "EnumConstantDecl", "green", L(7))) +
                 "," +
                 decl("0x15", "EnumDecl", "shape", L(8),
                      "\"scopedEnumTag\": \"class\"",
                      decl("0x16", "EnumConstantDecl", "circle", L(8))) +
                 "," + decl("0x17", "FunctionDecl", "area", L(9)) + "," +
                 decl("0x18", "FunctionDecl", "area", L(10)) + "," +
                 decl("0x19", "FunctionDecl", "operator==", L(11)) + "," +
                 decl("0x1a", "FunctionDecl", "helper", L(12),
                      "\"storageClass\": \"static\"") +
                 "," +
                 decl("0x1b", "VarDecl", "hidden", L(13),
                      "\"type\": {\"qualType\": \"const int\"}") +
                 "," +
                 decl("0x1c", "VarDecl", "answer", L(14),
                      "\"type\": {\"qualType\": \"const int\"}, \"inline\": "
                      "true, \"constexpr\": true") +
                 "," +
                 decl("0x1d", "VarDecl", "name", L(15),
                      "\"type\": {\"qualType\": \"const char *\"}") +
                 "," + decl("0x1e", "ClassTemplateDecl", "box", L(16)) + "," +
                 decl("0x1f", "FunctionTemplateDecl",
                      "<deduction guide for box>", L(17)) +
                 "," + decl("0x20", "ConceptDecl", "boxable", L(18)) + "," +
                 decl("0x21", "NamespaceDecl", "", L(19), {},
                      decl("0x22", "FunctionDecl", "anon", L(19))) +
                 "," +
                 decl("0x23", "NamespaceDecl", "detail", L(20), {},
                      decl("0x24", "FunctionDecl", "impl", L(20))) +
                 "," +
                 decl("0x25", "NamespaceDecl", "FxDetail", L(21), {},
                      decl("0x26", "FunctionDecl", "impl2", L(21))) +
                 "," +
                 decl("0x27", "ClassTemplateSpecializationDecl", "box", L(22)) +
                 "," +
                 decl("0x28", "CXXMethodDecl", "member", L(23),
                      "\"parentDeclContextId\": \"0x11\"") +
                 "," + decl("0x29", "FunctionDecl", "__reserved", L(24)) + "," +
                 decl("0x2a", "CXXRecordDecl", "fwd", L(25)) + "," +
                 decl("0x2b", "NamespaceAliasDecl", "alias", L(26)));
    std::string fx = decl("0x30", "NamespaceDecl", "fx", L(4), {},
                          fx_inner + "," +
                              decl("0x31", "NamespaceDecl", "aliases", L(30), {},
                                   decl("0x32", "UsingDecl", "fx::v1::point", L(31)) +
                                       "," +
                                       decl("0x33", "UsingShadowDecl", "", L(31),
                                            "\"isImplicit\": true, \"target\": "
                                            "{\"id\": \"0x11\", \"kind\": "
                                            "\"CXXRecordDecl\", \"name\": \"point\"}") +
                                       "," +
                                       decl("0x34", "UsingShadowDecl", "", L(32),
                                            "\"isImplicit\": true, \"target\": "
                                            "{\"id\": \"0x24\", \"kind\": "
                                            "\"FunctionDecl\", \"name\": \"impl\"}") +
                                       "," +
                                       decl("0x35", "UsingShadowDecl", "", L(33),
                                            "\"isImplicit\": true, \"target\": "
                                            "{\"id\": \"0x1e\", \"kind\": "
                                            "\"ClassTemplateDecl\", \"name\": \"box\"}")) +
                              "," +
                              decl("0x36", "NamespaceDecl", "all", L(40), {},
                                   decl("0x37", "UsingDirectiveDecl", "", L(41),
                                        "\"nominatedNamespace\": {\"id\": "
                                        "\"0x10\", \"kind\": \"NamespaceDecl\", "
                                        "\"name\": \"v1\"}")) +
                              "," +
                              decl("0x38", "NamespaceDecl", "chain", L(42), {},
                                   decl("0x39", "UsingDirectiveDecl", "", L(43),
                                        "\"nominatedNamespace\": {\"id\": "
                                        "\"0x36\", \"kind\": \"NamespaceDecl\", "
                                        "\"name\": \"all\"}")));
    std::string foreign = decl("0x40", "NamespaceDecl", "xml", L(2), {},
                               decl("0x41", "CXXRecordDecl", "parser", L(2)));
    std::string dep = decl("0x50", "NamespaceDecl", "dep", D(1), {},
                           decl("0x51", "NamespaceDecl", "abi_v2", D(1),
                                "\"isInline\": true",
                                decl("0x52", "CXXRecordDecl", "json", D(2),
                                     "\"completeDefinition\": true")));
    std::string c = decl("0x60", "LinkageSpecDecl", "", L(50),
                         "\"language\": \"C\"",
                         decl("0x61", "FunctionDecl", "fx_c_api", L(51)));
    return tu(dep + "," + foreign + "," + fx + "," + c);
}

bool exports(const facade::Facade &f, const std::string &qualified) {
    for (const auto &ns : f.namespaces) {
        std::string p;
        for (const auto &part : ns.path) {
            p += "::" + part;
        }
        for (const auto &e : ns.entries) {
            if (p + "::" + e.name == qualified) {
                return true;
            }
        }
    }
    return false;
}

std::string reason(const facade::Facade &f, const std::string &name) {
    for (const auto &e : f.exclusions) {
        if (e.name == name) {
            return e.reason;
        }
    }
    return {};
}

void test_rules() {
    auto dump = ast::read_dump(package_dump());
    facade::Spec spec;
    spec.module_name = "fx";
    spec.headers = {"<fx/fx.hpp>"};
    spec.roots = {"/pkg/include"};
    spec.filters.export_dependencies = {"dep::json", "dep::missing"};
    auto f = facade::build(dump, spec);
    for (const auto *name :
         {"::fx::v1::point", "::fx::v1::color", "::fx::v1::red", "::fx::v1::green",
          "::fx::v1::shape", "::fx::v1::area", "::fx::v1::operator==",
          "::fx::v1::answer", "::fx::v1::name", "::fx::v1::box",
          "::fx::v1::boxable", "::fx::v1::fwd", "::fx::aliases::point",
          "::fx::aliases::box", "::fx::all::point", "::fx::all::area",
          "::fx::chain::point", "::fx_c_api", "::dep::abi_v2::json"}) {
        check(exports(f, name), std::string("exports ") + name);
    }
    for (const auto *name :
         {"::fx::v1::circle", "::fx::v1::helper", "::fx::v1::hidden",
          "::fx::v1::anon", "::fx::v1::detail::impl", "::fx::v1::FxDetail::impl2",
          "::fx::v1::member", "::fx::v1::__reserved", "::xml::parser",
          "::fx::v1::alias", "::fx::aliases::impl"}) {
        check(!exports(f, name), std::string("does not export ") + name);
    }
    check(reason(f, "::fx::v1::helper").find("static") != std::string::npos,
          "static reason");
    check(reason(f, "::fx::v1::hidden").find("const") != std::string::npos,
          "const reason");
    check(reason(f, "::fx::v1::::anon").find("anonymous") != std::string::npos,
          "anonymous reason");
    check(reason(f, "::fx::v1::FxDetail::impl2").find("FxDetail") != std::string::npos,
          "suffix-matched implementation namespace");
    check(reason(f, "::xml::parser").find("does not define") != std::string::npos,
          "foreign forward declaration");
    check(reason(f, "::fx::aliases::impl").find("not exported") != std::string::npos,
          "using-declaration of an unexported name");
    check(reason(f, "::fx::v1::alias").find("namespace alias") != std::string::npos,
          "namespace alias");
    check(reason(f, "::dep::missing").find("--export-dependency") != std::string::npos,
          "missing dependency name");
    check(f.covered.size() >= 3, "covered categories");

    auto text = f.interface_unit(spec, "header line");
    check(text.starts_with("// header line\nmodule;\n#include <fx/fx.hpp>\n"),
          "interface prologue");
    check(text.find("export module fx;") != std::string::npos, "module decl");
    check(text.find("export namespace fx::inline v1 {") != std::string::npos,
          "inline namespace spelling");
    check(text.find("export namespace dep::inline abi_v2 {\nusing ::dep::abi_v2::json;") !=
              std::string::npos,
          "dependency in its inline namespace");
    check(text.find("export {\nusing ::fx_c_api;\n}") != std::string::npos,
          "global namespace block");
    check(text.find("#if !defined(__GNUC__) || defined(__clang__) || __GNUC__ >= 15\n"
                    "using ::fx::aliases::box;\n#endif") != std::string::npos,
          "GCC 14 guard for a class template in another namespace");
    auto v1 = text.find("export namespace fx::inline v1 {");
    auto v1_end = text.find("}", v1);
    auto block = text.substr(v1, v1_end - v1);
    check(block.find("using ::fx::v1::area;") != std::string::npos &&
              block.find("using ::fx::v1::area;") == block.rfind("using ::fx::v1::area;"),
          "overloads exported once per namespace");
    check(block.find("using ::fx::v1::box;") != std::string::npos &&
              block.find("#if") == std::string::npos,
          "no guard in the template's own namespace");
    check(text.find("export namespace fx::all {") != std::string::npos &&
              text.find("using ::fx::v1::box;\n#endif",
                        text.find("export namespace fx::all {")) != std::string::npos,
          "guard where a directive brings the template into another namespace");

    // Deterministic: the same dump gives the same text and report.
    auto again = facade::build(ast::read_dump(package_dump()), spec);
    check(again.interface_unit(spec) == f.interface_unit(spec) &&
              again.report() == f.report(),
          "deterministic output");

    // Filters.
    auto filtered = spec;
    filtered.filters.namespaces = {"fx::v1"};
    filtered.filters.exclude = {"fx::v1::area"};
    filtered.filters.export_dependencies.clear();
    auto g = facade::build(dump, filtered);
    check(exports(g, "::fx::v1::point") && !exports(g, "::fx::v1::area") &&
              !exports(g, "::fx::aliases::point") && !exports(g, "::fx_c_api"),
          "namespace and exclusion filters");
    check(reason(g, "::fx::v1::area").find("filter") != std::string::npos,
          "filter reason");
    // Ownership follows the roots.
    auto elsewhere = spec;
    elsewhere.roots = {"/somewhere/else"};
    elsewhere.filters.export_dependencies.clear();
    check(facade::build(dump, elsewhere).exported() == 0,
          "declarations outside the roots are not the package's");
}

void test_module_names() {
    for (const auto *ok : {"fx", "a.b.c", "CppRequests", "x_1", "stdx"}) {
        check(facade::valid_module_name(ok), std::string("valid ") + ok);
    }
    for (const auto *bad : {"", "std", "std.io", "std2", "a..b", ".a", "a.",
                            "1a", "a-b", "module", "a.export"}) {
        check(!facade::valid_module_name(bad), std::string("invalid ") + bad);
    }
    facade::Spec spec;
    spec.module_name = "a-b";
    check(throws([&] { facade::build(ast::Dump{}, spec); }),
          "build rejects an invalid module name");
}

void test_inspect_helpers() {
    check(inspect::header_spelling("/p/include/fx/fx.hpp",
                                   {"/p/include", "/p/include/fx"}) == "<fx.hpp>",
          "shortest spelling");
    check(inspect::header_spelling("/q/fx.hpp", {"/p/include"}).empty(),
          "header outside include dirs");
    check(inspect::default_library_dir("/usr/lib/x86_64-linux-gnu") &&
              inspect::default_library_dir("/usr/lib/") &&
              !inspect::default_library_dir("/opt/x/lib") &&
              !inspect::default_library_dir("/usr/lib/x86_64-linux-gnu/sub"),
          "default library directories");
}

} // namespace

int main() {
    test_location_state();
    test_chunks_and_escapes();
    test_depth_and_roots();
    test_errors();
    test_rules();
    test_module_names();
    test_inspect_helpers();

    // Macro extraction unit tests.
    {
        auto dm = macro::parse_dm_output(
            "#define __STDC__ 1\n"
            "#define FOO 42\n"
            "#define ADD(a, b) ((a) + (b))\n");
        check(dm.size() == 3 && dm["FOO"] == " 42" &&
                  dm["ADD"] == "(a, b) ((a) + (b))",
              "parse_dm_output");

        std::string dd_text =
            "# 1 \"/lib/a.h\"\n"
            "#define LIB_A_H\n"
            "#define VAL 10\n"
            "#define TEMP 99\n"
            "# 20 \"/lib/b.h\"\n"
            "#define VAL 20\n"
            "#undef TEMP\n"
            "#define CAT_IMPL(a, b) a##b\n"
            "#define CAT(a, b) CAT_IMPL(a, b)\n"
            "#define STR(x) #x\n"
            "#define LOG(fmt, ...) printf(fmt, __VA_ARGS__)\n"
            "#define HERE __LINE__\n"
            "#define FEAT_ON\n"
            "#define TYPE_LONG unsigned long\n";
        auto active = macro::parse_dd_output(dd_text, "/tmp/unit.cpp");
        check(!active.contains("TEMP"), "parse_dd_output respects #undef");
        check(active.contains("VAL") && active["VAL"].replacement == "20" &&
                  active["VAL"].origin == "/lib/b.h" &&
                  active["VAL"].line == 20,
              "parse_dd_output tracks redefinition provenance");
        check(macro::classify_preliminary(active["LIB_A_H"]) ==
                  macro::MacroKind::IncludeGuard,
              "include guard classified");
        check(macro::classify_preliminary(active["CAT_IMPL"]) ==
                  macro::MacroKind::TokenPasting,
              "token pasting classified");
        check(macro::classify_preliminary(active["STR"]) ==
                  macro::MacroKind::Stringification,
              "stringification classified");
        check(macro::classify_preliminary(active["LOG"]) ==
                  macro::MacroKind::Variadic,
              "variadic classified");
        check(macro::classify_preliminary(active["HERE"]) ==
                  macro::MacroKind::ContextDependent,
              "context dependent classified");
        check(macro::classify_preliminary(active["FEAT_ON"]) ==
                  macro::MacroKind::Configuration,
              "empty configuration macro classified");
        check(macro::classify_preliminary(active["VAL"]) ==
                  macro::MacroKind::Constant,
              "object-like candidate classified");
        check(macro::classify_preliminary(active["TYPE_LONG"]) ==
                  macro::MacroKind::Constant,
              "type candidate sent to probe");

        auto closure = macro::transitive_closure({active["CAT"]}, active);
        check(closure.size() == 2 && closure[0].name == "CAT_IMPL" &&
                  closure[1].name == "CAT",
              "transitive closure pulls helper before dependent");

        // Deeply nested AST JSON (> 64 levels) must parse without hitting depth cap.
        std::string deep = "{\"kind\":\"NamespaceDecl\",\"name\":\"probe\",\"inner\":["
                           "{\"kind\":\"VarDecl\",\"name\":\"macro_0\","
                           "\"type\":{\"qualType\":\"const int\"},\"constexpr\":true,"
                           "\"inner\":[";
        for (int i = 0; i < 80; ++i) {
            deep += "{\"kind\":\"ParenExpr\",\"inner\":[";
        }
        deep += "{\"kind\":\"IntegerLiteral\",\"value\":\"7\"}";
        for (int i = 0; i < 80; ++i) {
            deep += "]}";
        }
        deep += "]}]}";
        auto nodes = macro::parse_probe_ast(deep);
        check(nodes.size() == 1 && nodes[0].name == "macro_0" &&
                  nodes[0].is_constexpr && !nodes[0].is_invalid &&
                  !nodes[0].has_recovery,
              "parse_probe_ast handles nesting > 64");

        // StringLiteral extraction + capture-before-#undef emission order.
        std::string sl_json =
            "{\"kind\":\"NamespaceDecl\",\"inner\":[{"
            "\"kind\":\"VarDecl\",\"name\":\"macro_1\","
            "\"type\":{\"qualType\":\"const char *const\"},"
            "\"constexpr\":true,\"inner\":[{"
            "\"kind\":\"ImplicitCastExpr\",\"inner\":[{"
            "\"kind\":\"StringLiteral\",\"type\":{\"qualType\":\"const char[6]\"},"
            "\"value\":\"\\\"3.6.0\\\"\"}]}]}]}";
        auto sl_nodes = macro::parse_probe_ast(sl_json);
        check(sl_nodes.size() == 1 && sl_nodes[0].has_string_literal &&
                  sl_nodes[0].string_literal_value == "\"3.6.0\"" &&
                  sl_nodes[0].string_literal_type == "const char[6]",
              "parse_probe_ast extracts StringLiteral");

        macro::Result mr;
        mr.module_constants.push_back(
            {active["VAL"], macro::MacroKind::Constant,
             macro::MacroDestination::Module, "const int", "", "",
             "inline_constexpr", "", "", true, true});
        macro::MacroAnalysis str_a;
        str_a.candidate.name = "VER";
        str_a.kind = macro::MacroKind::StringLiteral;
        str_a.destination = macro::MacroDestination::Module;
        str_a.literal_elem_type = "const char";
        str_a.literal_value = "\"3.6.0\"";
        mr.module_strings.push_back(str_a);
        mr.module_types.push_back(
            {active["TYPE_LONG"], macro::MacroKind::TypeAlias,
             macro::MacroDestination::Module, "unsigned long", "", "",
             "using_alias", "", "", true, true});
        auto emitted = macro::module_sections("demo", mr);
        auto cap_pos = emitted.find("macro_0 = VAL;");
        auto undef_pos = emitted.find("#undef VAL");
        auto exp_pos = emitted.find("inline constexpr auto VAL =");
        check(cap_pos != std::string::npos && undef_pos != std::string::npos &&
                  exp_pos != std::string::npos && cap_pos < undef_pos &&
                  undef_pos < exp_pos,
              "module_sections captures before #undef then exports");
        check(emitted.find("inline constexpr const char VER[] = \"3.6.0\";") !=
                  std::string::npos,
              "module_sections emits constexpr char array for StringLiteral");
        check(emitted.find("using TYPE_LONG = cxx_make_module_demo_detail::type_0;") !=
                  std::string::npos,
              "module_sections emits type alias");
    }

    // Unnamed unscoped enum at namespace scope exports its enumerators.
    {
        auto text = tu(decl("0x2", "EnumDecl", "", loc("/lib/a.h", 1),
                            "\"completeDefinition\": true",
                            decl("0x3", "EnumConstantDecl", "IFF_PNG",
                                 loc("/lib/a.h", 2)) +
                                "," +
                                decl("0x4", "EnumConstantDecl", "IFF_BMP",
                                     loc("/lib/a.h", 3))));
        auto d = ast::read_dump(text);
        facade::Spec spec;
        spec.module_name = "img";
        spec.roots = {"/lib"};
        auto f = facade::build(d, spec);
        auto names = facade::exported_names(f);
        check(names.contains("::IFF_PNG") && names.contains("::IFF_BMP"),
              "unnamed unscoped enum exports its enumerators");
        auto plain = f.interface_unit(spec);
        check(plain.find("using ::IFF_PNG;") != std::string::npos &&
                  plain.find("_enum_detail") == std::string::npos,
              "default leaves unnamed enum enumerators as plain using");
        spec.gcc14_unnamed_enums = true;
        auto compat = f.interface_unit(spec);
        check(compat.find("inline constexpr auto e_0 = +::IFF_BMP;") !=
                      std::string::npos &&
                  compat.find("inline namespace cxx_make_module_img_enums") !=
                      std::string::npos &&
                  compat.find("inline constexpr auto IFF_PNG =") !=
                      std::string::npos,
              "gcc14_unnamed_enums emits guarded inline namespace workaround");
    }

    if (failures != 0) {
        std::cerr << failures << " failures\n";
        return 1;
    }
    std::cout << "modgen tests passed\n";
    return 0;
}
