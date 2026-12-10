// Unit tests for the dependency-scanning model: P1689 parsing (GCC and
// clang-scan-deps spellings), depfile classification, the module graph,
// stored records and the JSON reader. No compiler is run here.
#include "json.hpp"
#include "packages.hpp"
#include "scan.hpp"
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

DependencyScanResult unit(const std::string &source, Strings provides,
                          Strings requires_modules) {
    DependencyScanResult r;
    r.source = source;
    r.status = ScanStatus::Complete;
    auto reference = [](const std::string &name, bool interface) {
        ModuleReference m;
        m.name = name;
        m.kind = name.find(':') != std::string::npos ? ModuleKind::Partition
                                                     : ModuleKind::Named;
        m.interface = interface;
        return m;
    };
    for (const auto &p : provides) {
        r.provides.push_back(reference(p, true));
    }
    for (const auto &q : requires_modules) {
        r.requires_modules.push_back(reference(q, false));
    }
    return r;
}

bool has_problem(const DependencyGraph &g, GraphProblemKind kind,
                 std::string_view text = {}) {
    auto problems = g.problems();
    return std::ranges::any_of(problems, [&](const GraphProblem &p) {
        return p.kind == kind && p.detail.find(text) != std::string::npos;
    });
}

void test_json() {
    auto v = json::parse(R"({"a":[1,true,null,"xé😀"],"b":{}})");
    check(v.is_object() && v.find("a")->array().size() == 4, "json array");
    check(v.find("a")->array()[3].string() == "x\xc3\xa9\xf0\x9f\x98\x80",
          "json unicode escapes and surrogate pairs");
    check(v.find("missing") == nullptr, "json missing member");
    check(throws([] { json::parse(R"({"a":1,"a":2})"); }),
          "json duplicate key rejected");
    check(throws([] { json::parse("[1,]"); }), "json trailing comma");
    check(throws([] { json::parse("{} x"); }), "json trailing data");
    check(throws([] { json::parse(R"("\ud800")"); }), "json lone surrogate");
    check(throws([] { json::parse(std::string(100, '[')); }),
          "json depth limit");
    check(json::quote("a\"b\\\n\x01") == R"("a\"b\\\n\u0001")",
          "json quote escapes");
}

void test_p1689() {
    // GCC 14: version 0, no source-path on rules.
    const char *gcc = R"({
"rules": [{"primary-output": "app.o",
  "provides": [{"logical-name": "app", "is-interface": true}],
  "requires": [{"logical-name": "app:part"}, {"logical-name": "dep"},
               {"logical-name": "./h.hpp", "lookup-method": "include-quote",
                "source-path": "/src/h.hpp"}]}],
"version": 0, "revision": 0})";
    DependencyScanResult r;
    parse_p1689(gcc, r);
    check(r.provides.size() == 1 && r.provides[0].name == "app" &&
              r.provides[0].interface &&
              r.provides[0].kind == ModuleKind::Named,
          "gcc p1689 provides");
    check(r.requires_modules.size() == 3 &&
              r.requires_modules[0].kind == ModuleKind::Partition &&
              r.requires_modules[0].primary() == "app" &&
              r.requires_modules[2].kind == ModuleKind::HeaderUnit &&
              r.requires_modules[2].source_path == "/src/h.hpp",
          "gcc p1689 requires, partition and header unit");

    // clang-scan-deps: version 1, source-path on the provider.
    const char *clang = R"({"revision":0,"rules":[{"primary-output":"p.o",
"provides":[{"is-interface":true,"logical-name":"app:part",
"source-path":"/src/part.cppm"}]}],"version":1})";
    DependencyScanResult c;
    parse_p1689(clang, c);
    check(c.provides.size() == 1 &&
              c.provides[0].kind == ModuleKind::Partition &&
              c.provides[0].source_path == "/src/part.cppm" &&
              c.requires_modules.empty(),
          "clang p1689 partition provider");

    DependencyScanResult bad;
    check(throws([&] { parse_p1689(R"({"rules":[]})", bad); }),
          "p1689 without a rule");
    check(throws([&] {
              parse_p1689(R"({"rules":[{"provides":[{"is-interface":true}]}]})",
                          bad);
          }),
          "p1689 provider without a name");
    check(throws([&] { parse_p1689("not json", bad); }), "p1689 not json");
}

void test_declares_modules() {
    check(declares_modules("export module m;\n"), "export module");
    check(declares_modules("module;\n#include <x>\nmodule m;\n"),
          "global module fragment");
    check(declares_modules("  import std;\n"), "import");
    check(declares_modules("export import :part;\n"), "export import");
    check(!declares_modules("#include <vector>\nint module_count;\n"),
          "identifier starting with module");
    check(!declares_modules("// import x;\n/* module m;\n*/ int main(){}\n"),
          "commented out");
    check(!declares_modules("int imported = 0;\n"), "identifier import");
    check(declares_modules("/* c */ import math;\n"), "comment, import");
    check(declares_modules("/* a */ /* b */ export import m;\n"),
          "comments, export import");
    check(declares_modules("/* multi\nline */ import m;\n"),
          "multi-line comment, import");
    check(declares_modules("export\timport m;\n"), "export, tab");
    check(!declares_modules("exported_value = 1;\n"), "identifier export");
    // Literals, splices and directives are not module lines.
    check(!declares_modules("auto s = R\"(\nimport foo;\n)\";\n"),
          "raw string");
    check(!declares_modules("auto s = u8R\"x(\nmodule m;\n)x\";\n"),
          "prefixed raw string with delimiter");
    check(!declares_modules("const char*s=\"a\\\nimport x;\";\n"),
          "string continued on the next line");
    check(!declares_modules("#define X \\\n  import foo;\n"),
          "macro definition continued");
    check(!declares_modules("int x = 1'000;\nchar c = '\\'';\n"),
          "digit separator and character literal");
    check(declares_modules("exp\\\nort module m;\n"), "spliced keyword");
    check(declares_modules("export /* note */ module neg;\n"),
          "comment between export and module");
    check(declares_modules("import\"h.hpp\";\n"), "header unit, quotes");
    // The tokens after the keyword decide ([cpp.module], [cpp.import]).
    check(!declares_modules("int module;\nmodule = 3;\n"),
          "module as a variable");
    check(!declares_modules("import::f();\n"), "import then ::");
    check(!declares_modules("import(3);\n"), "import as a function");
    check(declares_modules("module :private;\n"), "private fragment");
    check(declares_modules("import :part;\n"), "partition import");
    check(!declares_modules("x = 1; import m;\n"), "not at a line start");
    // Header units, as written.
    auto d = module_directives("import <vector>;\n"
                               "/*\nimport <hidden>;\n*/\n"
                               "auto t = R\"(\nimport <text>\n)\";\n"
                               "export import \"local.hpp\";\n");
    check(d.found && d.header_units ==
                         std::vector<std::string>{"<vector>", "\"local.hpp\""},
          "header units");
}

void test_signature() {
    auto sig = [](std::string_view text) {
        return module_directives(text).signature;
    };
    const std::string head = "#include <vector>\n#define N 3\nimport std;\n";
    const auto base = sig(head + "int main(){ std::println(\"a\"); }\n");
    check(base.has_value(), "signature of a plain script");
    check(base == sig(head + "int main(){ std::println(\"b {}\", N); }\n"
                             "// a comment\nint f(){ return 'x'; }\n"),
          "body edits keep the signature");
    check(base != sig("#include <map>\n#define N 3\nimport std;\n"
                      "int main(){}\n"),
          "include change");
    check(base != sig("#include <vector>\n#define N 4\nimport std;\n"
                      "int main(){}\n"),
          "macro change");
    check(base != sig("#include <vector>\n#define N 3\nimport std.compat;\n"
                      "int main(){}\n"),
          "import change");
    check(base != sig("\n" + head + "int main(){}\n"),
          "directives moved to other lines");
    check(base != sig("#include \\\n<vector>\n#define N 3\nimport std;\n"
                      "int main(){}\n"),
          "spliced lines count as physical lines");
    check(sig("int a;\n%:include <x>\n") != sig("int a;\n%:include <y>\n"),
          "digraph directives");
    check(sig("int a;\n#if 0\nint b;\n#endif\n") !=
              sig("int a;\n#if 1\nint b;\n#endif\n"),
          "conditions");
    check(sig("auto s = \"#include <x>\";\n") ==
              sig("auto s = \"#include <y>\";\n"),
          "directive spellings in literals are body");
    check(sig("auto s = R\"(\n#include <x>\n)\";\n") ==
              sig("auto s = R\"(\n#include <y>\n)\";\n"),
          "raw strings are body");
    for (const char *hazard :
         {"_Pragma(\"push_macro(\\\"N\\\")\")\n", "int x = __COUNTER__;\n",
          "/* open\n#include <x>\n", "auto s = R\"(\n#include <x>\n",
          "import\nstd;\n"}) {
        check(!sig(hazard).has_value(), std::string("no signature: ") + hazard);
    }
}

void test_depfile(const fs::path &root) {
    TempDir dir(root);
    const auto d = dir.path;
    fs::create_directories(d / "inc");
    fs::create_directories(d / "toolchain/lib/gcc/x/14/include");
    atomic_write(d / "main.cpp", "int main(){}\n");
    atomic_write(d / "inc/local.hpp", "\n");
    atomic_write(d / "forced.hpp", "\n");
    atomic_write(d / "macros.hpp", "\n");
    atomic_write(d / "toolchain/lib/gcc/x/14/include/stddef.h", "\n");

    Compiler compiler;
    compiler.command = {(d / "toolchain/bin/g++").string()};
    compiler.include_roots = {(d / "toolchain/lib/gcc/x/14/include").string()};
    const Strings flags{"-include", (d / "forced.hpp").string(), "-imacros",
                        (d / "macros.hpp").string()};
    const std::string depfile =
        "out.o: " + (d / "main.cpp").string() + " " +
        (d / "forced.hpp").string() + " \\\n " + (d / "macros.hpp").string() +
        " " + (d / "inc/local.hpp").string() + " " +
        (d / "toolchain/lib/gcc/x/14/include/stddef.h").string() +
        " /usr/include/stdio.h gen/missing.hpp " +
        (d / "inc/local.hpp").string() + "\n";
    DependencyScanResult r;
    apply_depfile(depfile, compiler, flags, d / "main.cpp", r);

    auto role = [&](const std::string &suffix) {
        for (const auto &f : r.files) {
            if (f.path.ends_with(suffix)) {
                return std::string(role_name(f.role));
            }
        }
        return std::string("absent");
    };
    check(role("main.cpp") == "source", "depfile source role");
    check(role("forced.hpp") == "forced-include", "depfile -include role");
    check(role("macros.hpp") == "macro-file", "depfile -imacros role");
    check(role("inc/local.hpp") == "local-header", "depfile local role");
    check(role("stddef.h") == "toolchain-resource", "depfile resource role");
    if (fs::exists("/usr/include/stdio.h")) {
        check(role("stdio.h") == "system-header", "depfile system role");
    }
    check(std::ranges::count_if(r.files,
                                [](const FileDependency &f) {
                                    return f.path.ends_with("local.hpp");
                                }) == 1,
          "depfile entries deduplicated");
    check(r.missing.size() == 1 && r.missing[0].spelling == "gen/missing.hpp",
          "depfile -MG entry reported missing, not as a file");
    check(std::ranges::all_of(r.files,
                              [](const FileDependency &f) {
                                  return f.evidence == Evidence::Observed;
                              }),
          "depfile entries are observed");
}

void test_graph() {
    {
        DependencyGraph g;
        g.units = {unit("main.cpp", {}, {"app"}),
                   unit("app.cppm", {"app"}, {"app:part"}),
                   unit("part.cppm", {"app:part"}, {})};
        auto order = g.module_order();
        check(order == std::vector<std::size_t>{2, 1, 0},
              "module order puts providers first");
        check(g.problems().empty(), "valid module graph has no problems");
    }
    {
        DependencyGraph g;
        g.units = {unit("a.cppm", {"a"}, {"b"}), unit("b.cppm", {"b"}, {"c"}),
                   unit("c.cppm", {"c"}, {"a"})};
        check(g.module_order().empty(), "cycle has no order");
        check(has_problem(g, GraphProblemKind::ModuleCycle, "a"),
              "cycle detected");
    }
    {
        DependencyGraph g;
        g.units = {unit("x.cppm", {"m"}, {}), unit("y.cppm", {"m"}, {}),
                   unit("main.cpp", {}, {"m", "absent"})};
        check(has_problem(g, GraphProblemKind::DuplicateProvider, "m"),
              "duplicate provider");
        check(has_problem(g, GraphProblemKind::MissingProvider, "absent"),
              "missing provider");
    }
    {
        // A unit of module "a" that imports a partition of another module.
        DependencyGraph g;
        g.units = {unit("a.cppm", {"a"}, {"b:part"}),
                   unit("bp.cppm", {"b:part"}, {})};
        check(has_problem(g, GraphProblemKind::PartitionMismatch, "b:part"),
              "partition of another module");
    }
    {
        DependencyGraph g;
        auto u = unit("t.cpp", {}, {});
        u.status = ScanStatus::Partial;
        u.missing.push_back({"curl/curl.h", "not found"});
        g.units = {u, unit("v.cpp", {}, {})};
        g.toolchains = {"tc1", "tc2"};
        check(has_problem(g, GraphProblemKind::IncompleteScan, "t.cpp"),
              "incomplete scan reported");
        check(has_problem(g, GraphProblemKind::UnresolvedDependency,
                          "curl/curl.h"),
              "unresolved include reported");
        check(has_problem(g, GraphProblemKind::ToolchainMismatch),
              "toolchain mismatch reported");
    }
    {
        DependencyGraph g;
        g.units = {unit("a.cppm", {"a"}, {})};
        auto doc = json::parse(g.json());
        check(doc.find("units")->array().size() == 1 &&
                  doc.find("problems")->array().empty(),
              "graph json parses");
        check(g.dot().starts_with("digraph"), "graph dot");
    }
}

void test_records() {
    DependencyScanResult r = unit("/s/a.cppm", {"a"}, {"b"});
    r.backend = "clang-scan-deps";
    r.scanner = "/bin/clang-scan-deps (23.1.2)";
    r.files = {{"/s/a.cppm", FileRole::Source, Evidence::Observed},
               {"/s/pch.hpp", FileRole::Pch, Evidence::Inferred}};
    r.missing = {{"gen.hpp", "missing"}};
    r.diagnostics = {"note"};
    auto back = DependencyScanResult::parse(r.serialize());
    check(back.source == r.source && back.files == r.files &&
              back.provides == r.provides &&
              back.requires_modules == r.requires_modules &&
              back.missing == r.missing && back.status == r.status &&
              back.diagnostics == r.diagnostics && back.scanner == r.scanner,
          "scan result round trip");
    check(throws([] { DependencyScanResult::parse("garbage"); }),
          "scan result garbage rejected");
    auto truncated = r.serialize();
    truncated.resize(truncated.size() / 2);
    check(throws([&] { DependencyScanResult::parse(truncated); }),
          "scan result truncation rejected");

    PackageResolution p;
    p.query = "curl/curl.h";
    p.confidence = Confidence::Ambiguous;
    p.modules = {"libcurl"};
    p.cflags = {"-I/usr/include/x", "-pthread", "-pthread"};
    p.libs = {"-lcurl", "-pthread"};
    p.candidates = {"a", "b"};
    p.provenance = {"dpkg: x owns y"};
    p.metadata = {"/usr/lib/pkgconfig/libcurl.pc"};
    p.message = "m";
    auto q = PackageResolution::parse(p.serialize());
    check(q.query == p.query && q.confidence == p.confidence &&
              q.cflags == p.cflags && q.libs == p.libs &&
              q.candidates == p.candidates && q.metadata == p.metadata &&
              q.message == p.message,
          "package resolution round trip keeps repeated flags in order");
    check(throws([] { PackageResolution::parse("x"); }),
          "package resolution garbage rejected");
    check(json::parse(p.json()).find("confidence")->string() == "ambiguous",
          "package resolution json");
}
} // namespace

int main() {
    try {
        test_json();
        test_p1689();
        test_declares_modules();
        test_signature();
        test_depfile(fs::temp_directory_path());
        test_graph();
        test_records();
    } catch (const std::exception &e) {
        std::cerr << "FAIL: unexpected exception: " << e.what() << "\n";
        return 1;
    }
    if (failures != 0) {
        std::cerr << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "scan tests passed\n";
    return 0;
}
