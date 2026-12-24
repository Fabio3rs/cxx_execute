#!/usr/bin/env -S cxx_execute
#include "../../src/json.hpp"
#include "../../tools/script_support.hpp"
#include <atomic>
#include <charconv>
#include <set>
#include <syncstream>
#include <utility>

using namespace script;
namespace json = cxx::json;
using namespace std::string_literals;

namespace {
volatile sig_atomic_t interrupted = 0;
void stop(int) { interrupted = 1; }

constexpr auto missing_dependency = "SKIPPED_MISSING_DEPENDENCY";
constexpr auto unsupported_compiler = "SKIPPED_UNSUPPORTED_COMPILER";

struct Case {
    std::string category, name, apt, package, header, fallback, body;
};
using Cases = std::vector<Case>;

const std::map<std::string, Args> groups{
    {"pcre2_combined", {"pcre2_8b", "pcre2_16b", "pcre2_32b"}},
    {"fmt_spdlog", {"fmt", "spdlog"}},
    {"graphics_combined", {"glm", "glfw", "vulkan"}},
    {"ffmpeg_combined", {"avcodec", "avformat", "avutil"}},
    {"icu_combined", {"icu_uc", "icu_i18n"}},
};
const std::map<std::string, Args> cmake_targets{
    {"fmt", {"fmt", "fmt::fmt"}},
    {"nlohmann_json", {"nlohmann_json", "nlohmann_json::nlohmann_json"}},
    {"glm", {"glm", "glm::glm"}},
    {"eigen", {"Eigen3", "Eigen3::Eigen"}},
    {"spdlog", {"spdlog", "spdlog::spdlog"}},
    {"yaml_cpp", {"yaml-cpp", "yaml-cpp"}},
    {"catch2", {"Catch2", "Catch2::Catch2"}},
    {"xtensor", {"xtensor", "xtensor"}},
    {"tbb", {"TBB", "TBB::tbb"}},
    {"xlnt", {"Xlnt", "xlnt::xlnt"}},
};
const std::map<std::string, int> widths{
    {"pcre2", 8},      {"pcre2_8b", 8},       {"pcre2_16b", 16},
    {"pcre2_32b", 32}, {"pcre2_explicit", 0},
};
const std::set<std::string> c_linkage{"avcodec",  "avformat", "avutil",
                                      "avfilter", "swscale",  "swresample"};
const std::map<std::string, Args> extra{
    {"leptonica", {"--gcc14-unnamed-enums"}},
    {"opencv4_no_static", {"--disable-wrap-static"}},
    {"tbb", {"--export-public-usings"}},
    {"icu_uc", {"--macro-prefix=U_"}},
    {"icu_i18n", {"--macro-prefix=U_", "--macro-prefix=UCOL_"}},
    {"pcre2_explicit", {"--lib=-lpcre2-16", "--lib=-lpcre2-32"}},
};
const std::map<std::string, Args> preambles{
    {"jpeg", {"#include <cstddef>", "#include <cstdio>"}},
    {"glfw", {"#define GLFW_INCLUDE_NONE"}},
    {"avfilter", {"#include <cstdint>", "#define __STDC_CONSTANT_MACROS"}},
};
const std::map<std::string, std::string> support{
    {"fmt", "#include <string>\n"},
    {"nlohmann_json", "#include <string>\n"},
    {"vulkan", "#include <cstdint>\n"},
    {"gtest", "#include <cstdlib>\n"},
    {"cpprequests", "#include <string_view>\n"},
};
const std::map<std::string, std::string> fixtures{
    {"fmt", R"(
struct matrix_value { int n; };
template<> struct fmt::formatter<matrix_value> : fmt::formatter<int> {
    auto format(const matrix_value& value, fmt::format_context& context) const {
        return fmt::formatter<int>::format(value.n, context);
    }
};
)"},
    {"nlohmann_json", R"(
struct matrix_value { int n; };
inline void to_json(nlohmann::json& j, const matrix_value& v) { j = {{"n", v.n}}; }
inline void from_json(const nlohmann::json& j, matrix_value& v) { v.n = j.at("n").get<int>(); }
)"},
    {"gtest", R"(
struct matrix_test : testing::Test {
    void TestBody() override {
        if (testing::UnitTest::GetInstance()->current_test_info() == nullptr) std::abort();
    }
};
)"},
};
const std::map<std::string, Args> icu_functions{
    {"icu_uc", {"unorm2_getNFCInstance", "unorm2_normalize"}},
    {"icu_i18n", {"ucol_open", "ucol_strcoll", "ucol_close"}},
};
const std::map<std::string, std::string> second_unit_probes{
    {"catch2", "return sizeof(Catch::Session) == 0;"},
    {"gtest", "return testing::UnitTest::GetInstance() == nullptr;"},
};

template <class Map>
typename Map::mapped_type get(const Map &map, const std::string &name) {
    auto it = map.find(name);
    return it == map.end() ? typename Map::mapped_type{} : it->second;
}

void append(Args &out, const Args &items) {
    out.insert(out.end(), items.begin(), items.end());
}

std::string join(const Args &items, std::string_view sep) {
    std::string out;
    for (const auto &item : items) {
        if (!out.empty())
            out += sep;
        out += item;
    }
    return out;
}

std::string strip(std::string_view text) {
    const auto start = text.find_first_not_of(" \t\r\n");
    if (start == std::string_view::npos)
        return {};
    return std::string(
        text.substr(start, text.find_last_not_of(" \t\r\n") - start + 1));
}

std::string replace(std::string text, std::string_view from,
                    std::string_view to) {
    for (std::size_t i = 0; (i = text.find(from, i)) != std::string::npos;
         i += to.size()) {
        text.replace(i, from.size(), to);
    }
    return text;
}

json::Value j(std::string value) { return {std::move(value)}; }
json::Value j(double value) { return {value}; }
json::Value j(bool value) { return {value}; }
json::Value j(json::Object value) {
    return {std::make_shared<json::Object>(std::move(value))};
}
json::Value j(json::Array value) {
    return {std::make_shared<json::Array>(std::move(value))};
}
json::Value j(const Args &values) {
    json::Array out;
    for (const auto &value : values)
        out.push_back(j(value));
    return j(std::move(out));
}

std::string render(const json::Value &value) {
    if (value.is_object()) {
        Args members;
        for (const auto &[key, item] : value.object()) {
            members.push_back(json::quote(key) + ": " + render(item));
        }
        return "{" + join(members, ", ") + "}";
    }
    if (value.is_array()) {
        Args items;
        for (const auto &item : value.array())
            items.push_back(render(item));
        return "[" + join(items, ", ") + "]";
    }
    if (value.is_string())
        return json::quote(value.string());
    if (auto number = std::get_if<double>(&value.data))
        return std::to_string(*number);
    if (auto boolean = std::get_if<bool>(&value.data))
        return *boolean ? "true" : "false";
    return "null";
}

std::string field(const json::Object &object, const std::string &key) {
    auto it = object.find(key);
    return it == object.end() || !it->second.is_string() ? ""
                                                         : it->second.string();
}

Args strings(const json::Value *value) {
    Args out;
    if (value && value->is_array()) {
        for (const auto &item : value->array())
            if (item.is_string())
                out.push_back(item.string());
    }
    return out;
}

// pkg-config emits shell-escaped arguments. Parse its words without running a
// shell.
Args words(std::string_view text) {
    Args out;
    std::string word;
    char quote = 0;
    bool escape = false;
    for (char c : text) {
        if (escape) {
            word += c;
            escape = false;
        } else if (c == '\\' && quote != '\'') {
            escape = true;
        } else if (quote) {
            if (quote == c)
                quote = 0;
            else
                word += c;
        } else if (c == '\'' || c == '"') {
            quote = c;
        } else if (std::isspace(static_cast<unsigned char>(c))) {
            if (!word.empty())
                out.push_back(std::exchange(word, {}));
        } else {
            word += c;
        }
    }
    if (!word.empty())
        out.push_back(std::move(word));
    return out;
}

int number(std::string_view text) {
    int result = 0;
    std::from_chars(text.data(), text.data() + text.size(), result);
    return result;
}

fs::path temporary(const fs::path &parent, const std::string &prefix) {
    auto path = (parent / (prefix + "-XXXXXX")).string();
    require(::mkdtemp(path.data()) != nullptr,
            "mkdtemp failed under " + parent.string());
    return path;
}

Cases load_catalog(const fs::path &file) {
    Cases result;
    for (auto line : split(read(file), '\n')) {
        if (line.empty() || line.starts_with('#'))
            continue;
        auto parts = split(line, '\t');
        require(parts.size() == 6 || parts.size() == 7,
                "Invalid catalog entry: " + line);
        parts.resize(7);
        result.push_back({parts[0], parts[1], parts[2], parts[3], parts[4],
                          parts[5], parts[6]});
    }
    return result;
}

struct Settings {
    std::string launcher, generator, ast,
        standard = "c++23", macros = "constants,types", pch = "auto";
    fs::path root, rerun;
    Args drivers, cases, categories, prefixes;
    std::map<std::string, std::string> references;
    int jobs = 2, timeout = 180;
    bool automatic = false, interop = false, warm = false,
         allow_failures = false, reference_run = false;
};

void usage() {
    std::cout << R"(Usage: run.cpp <cxx_execute> <cxx_make_module> [options]
  --case NAME             Select a library or coexistence case (repeatable)
  --category NAME         Select c, cpp, graphics or regression
  --compiler DRIVER       Select a consumer compiler (repeatable)
  --ast-compiler CLANG    Select the Clang extractor (default: newest detected)
  --standard c++20|c++23
  --macros none|constants|types|constants,types
  --ast-pch auto|on|off|verify
  --jobs N --timeout SECONDS --output DIR --prefix DIR
  --compare CASE=FILE --reference-run --automatic --interop --warm-generation
  --rerun REPORT_JSON --allow-failures
)";
}

Settings settings(int argc, char **argv) {
    require(argc >= 3,
            "Expected the launcher and generator paths. See --help.");
    Settings s;
    s.launcher = fs::absolute(argv[1]).string();
    s.generator = fs::absolute(argv[2]).string();
    std::map<std::string_view, Args *> lists{{"--case", &s.cases},
                                             {"--category", &s.categories},
                                             {"--compiler", &s.drivers},
                                             {"--prefix", &s.prefixes}};
    std::map<std::string_view, std::string *> values{
        {"--ast-compiler", &s.ast},
        {"--standard", &s.standard},
        {"--macros", &s.macros},
        {"--ast-pch", &s.pch}};
    std::map<std::string_view, bool *> switches{
        {"--automatic", &s.automatic},
        {"--interop", &s.interop},
        {"--warm-generation", &s.warm},
        {"--allow-failures", &s.allow_failures},
        {"--reference-run", &s.reference_run}};
    for (int i = 3; i < argc; ++i) {
        std::string_view option(argv[i]);
        auto equal = option.find('=');
        auto key = option.substr(0, equal);
        auto value = [&]() {
            if (equal != std::string_view::npos)
                return std::string(option.substr(equal + 1));
            require(++i < argc, "Missing value for " + std::string(key));
            return std::string(argv[i]);
        };
        if (auto found = lists.find(key); found != lists.end())
            found->second->push_back(value());
        else if (auto found = values.find(key); found != values.end())
            *found->second = value();
        else if (auto found = switches.find(key); found != switches.end())
            *found->second = true;
        else if (key == "--jobs")
            s.jobs = number(value());
        else if (key == "--timeout")
            s.timeout = number(value());
        else if (key == "--output")
            s.root = fs::absolute(value());
        else if (key == "--rerun")
            s.rerun = fs::absolute(value());
        else if (key == "--compare") {
            auto pair = value();
            auto separator = pair.find('=');
            require(separator != std::string::npos,
                    "Expected --compare CASE=FILE");
            s.references[pair.substr(0, separator)] =
                fs::absolute(pair.substr(separator + 1)).string();
        } else {
            throw std::runtime_error("Unknown option " + std::string(key));
        }
    }
    require(s.jobs > 0 && s.timeout > 0, "Jobs and timeout must be positive.");
    require(s.standard == "c++20" || s.standard == "c++23",
            "Unsupported language standard.");
    require(
        std::set<std::string>{"none", "constants", "types", "constants,types"}
            .contains(s.macros),
        "Invalid macro mode.");
    require(
        std::set<std::string>{"auto", "on", "off", "verify"}.contains(s.pch),
        "Invalid AST PCH mode.");
    for (auto &prefix : s.prefixes)
        prefix = fs::absolute(prefix).string();
    return s;
}

struct Driver {
    std::string path, version;
    int major = 0;
    bool clang = false;
};

Driver identify(const std::string &name) {
    Driver out;
    out.path = which(name);
    if (out.path.empty())
        return out;
    auto result = run({out.path, "--version"});
    out.version = result.out.substr(0, result.out.find('\n'));
    const auto marker = std::string_view(out.version).find("clang version ");
    out.clang = marker != std::string_view::npos;
    out.major = out.clang
                    ? number(std::string_view(out.version).substr(marker + 14))
                    : number(run({out.path, "-dumpversion"}).out);
    return out;
}

std::vector<Driver> inventory(const fs::path &home) {
    std::set<std::string> paths;
    auto add = [&](const fs::path &base, auto selector) {
        std::error_code ec;
        for (fs::directory_iterator it(base, ec), end; !ec && it != end;
             it.increment(ec)) {
            selector(it->path());
        }
    };
    add("/usr/bin", [&](const fs::path &p) {
        auto name = p.filename().string();
        if (name.starts_with("clang++") || name.starts_with("g++"))
            paths.insert(p.string());
    });
    add(home / ".llvm/toolchains",
        [&](const fs::path &p) { paths.insert((p / "bin/clang++").string()); });
    add(home / ".local", [&](const fs::path &p) {
        auto name = p.filename().string();
        if (name.starts_with("gcc-"))
            paths.insert((p / "usr/bin" / ("g++-" + name.substr(4))).string());
    });
    for (const auto *name : {"clang++", "g++", "g++-16"}) {
        if (auto path = which(name); !path.empty())
            paths.insert(path);
    }
    std::set<fs::path> seen;
    std::vector<Driver> result;
    for (const auto &path : paths) {
        std::error_code ec;
        auto real = fs::canonical(path, ec);
        if (!ec && seen.insert(real).second) {
            auto driver = identify(path);
            if (driver.major > 0)
                result.push_back(std::move(driver));
        }
    }
    return result;
}

struct TimedOut : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct Interrupted {};

void terminate_session(pid_t session) {
    for (const auto &entry : fs::directory_iterator("/proc")) {
        auto pid = number(entry.path().filename().string());
        if (pid > 0 && ::getsid(pid) == session)
            ::kill(pid, SIGKILL);
    }
}

std::string pcre_body(int width, bool generic = false) {
    const auto suffixed = generic ? "" : "_" + std::to_string(width);
    const auto type_suffix = generic ? "" : std::to_string(width);
    auto result = replace(R"(
    using unit = PCRE2_UCHAR@type@;
    const unit pattern[] = {'a','+'}, input[] = {'a','a','a'};
    int error;
    PCRE2_SIZE offset;
    auto* code = pcre2_compile@suffix@(pattern, 2, 0, &error, &offset, nullptr);
    if (!code) return 1;
    auto* match = pcre2_match_data_create_from_pattern@suffix@(code, nullptr);
    int rc = match ? pcre2_match@suffix@(code, input, 3, 0, 0, match, nullptr) : -1;
    bool ok = rc == 1 && pcre2_get_ovector_pointer@suffix@(match)[1] == 3;
    pcre2_match_data_free@suffix@(match);
    pcre2_code_free@suffix@(code);
    return !ok;
)",
                          "@type@", type_suffix);
    return replace(std::move(result), "@suffix@", suffixed);
}

std::string program(const std::string &body) {
    if (body.empty())
        return "int main() {}\n";
    return "extern \"C\" int puts(const char*);\n"
           "int main(){puts(\"matrix: main entered\");\n" +
           body + "\n}\n";
}

std::string body(const Case &c) {
    if (!widths.contains(c.name))
        return c.body;
    if (int width = widths.at(c.name))
        return pcre_body(width);
    std::string out;
    for (int width : {8, 16, 32})
        out += "if ([]() -> int {" + pcre_body(width) + "}()) return 1;\n";
    return out;
}

Args prelude(const Case &c) {
    auto lines = get(preambles, c.name);
    if (widths.contains(c.name))
        lines.push_back("#define PCRE2_CODE_UNIT_WIDTH " +
                        std::to_string(widths.at(c.name)));
    return lines;
}

std::string includes(const Case &c) {
    auto header = "#include <" + c.header + ">\n";
    if (c_linkage.contains(c.name))
        header = "extern \"C\" {\n" + header + "}\n";
    auto lines = prelude(c);
    return lines.empty() ? header : join(lines, "\n") + "\n" + header;
}

bool linker_flag(const std::string &flag) {
    return flag.starts_with("-l") || flag.starts_with("-L") ||
           flag.starts_with("-Wl,") || flag.ends_with(".a") ||
           flag.ends_with(".so");
}

struct Discovery {
    std::string status;
    Args generate, flags;
};

class Probe {
  public:
    Probe(const Settings &settings, const Driver &driver,
          const std::string &name, const Cases &catalog, const fs::path &home)
        : s(settings), compiler(driver.path), cases(catalog),
          root(temporary(s.root, name)), env(isolated(root)),
          prefixes(s.prefixes) {
        env["TMPDIR"] = (root / "tmp").string();
        env["XDG_DATA_DIRS"] = (root / "system-data").string();
        env["LC_ALL"] = "C";
        env["OMP_NUM_THREADS"] = "1";
        fs::create_directories(env.at("TMPDIR"));
        prefixes.push_back((home / ".local").string());
        Args paths;
        auto arch = strip(run({compiler, "-dumpmachine"}, env, root).out);
        for (const auto &prefix : prefixes) {
            for (const auto &sub : Args{"lib/pkgconfig", "lib64/pkgconfig",
                                        "lib/" + arch + "/pkgconfig",
                                        std::string("share/pkgconfig")}) {
                auto dir = fs::path(prefix) / sub;
                if (fs::is_directory(dir))
                    paths.push_back(dir.string());
            }
        }
        if (!env["PKG_CONFIG_PATH"].empty())
            paths.push_back(env["PKG_CONFIG_PATH"]);
        env["PKG_CONFIG_PATH"] = join(paths, ":");
        auto cmake = prefixes;
        if (!env["CMAKE_PREFIX_PATH"].empty())
            cmake.push_back(env["CMAKE_PREFIX_PATH"]);
        env["CMAKE_PREFIX_PATH"] = join(cmake, ":");
        append(prefixes, {"/usr/local", "/usr"});
        result = {{"name", j(name)},
                  {"compiler", j(compiler)},
                  {"compiler_version", j(driver.version)},
                  {"directory", j(root.string())},
                  {"standard", j(s.standard)},
                  {"ast_compiler", j(s.ast)},
                  {"macro_mode", j(s.macros)},
                  {"ast_pch_mode", j(s.pch)},
                  {"interoperability_requested", j(s.interop)}};
    }

    json::Object finish(const std::string &name) {
        Args packages;
        try {
            if (groups.contains(name)) {
                for (const auto &member : groups.at(name)) {
                    if (!find(member).apt.empty())
                        packages.push_back(find(member).apt);
                }
                result["status"] = j(group(name));
            } else {
                const auto &c = find(name);
                if (!c.apt.empty())
                    packages.push_back(c.apt);
                result["status"] = j(single(c));
            }
        } catch (const TimedOut &error) {
            result["status"] = j(std::string("TIMEOUT"));
            result["detail"] = j(std::string(error.what()));
        } catch (const Interrupted &) {
            result["status"] = j(std::string("INTERRUPTED"));
        } catch (const std::exception &error) {
            result["status"] = j(std::string("FAIL_HARNESS"));
            result["detail"] = j(std::string(error.what()));
        }
        std::osyncstream(std::cout)
            << name << " [" << fs::path(compiler).filename().string()
            << "]: " << field(result, "status") << std::endl;
        result["apt"] = j(packages);
        result["steps"] = j(std::move(steps));
        result["libraries"] = j(std::move(libraries));
        return std::move(result);
    }

  private:
    const Settings &s;
    const std::string compiler;
    const Cases &cases;
    const fs::path root;
    Env env;
    Args prefixes;
    json::Object result, libraries;
    json::Array steps;

    const Case &find(const std::string &name) const {
        auto it = std::ranges::find(cases, name, &Case::name);
        require(it != cases.end(), "Unknown case " + name);
        return *it;
    }

    Result command(const std::string &name, const Args &args) {
        if (interrupted)
            throw Interrupted{};
        const auto log = root / (name + ".log");
        const auto rss = root / (name + ".rss");
        Args argv{"/usr/bin/time", "-f", "%M", "-o", rss.string(), "--"};
        append(argv, args);
        Process child(argv, env, root, "", false, true);
        auto deadline = child.start + std::chrono::seconds(s.timeout);
        while (!child.poll() && !interrupted && Clock::now() < deadline) {
            std::this_thread::sleep_for(50ms);
        }
        const bool stopped = !child.done;
        if (stopped)
            terminate_session(child.pid);
        auto run_result = child.wait(s.timeout + 3);
        write(log, run_result.out + run_result.err);
        const auto bytes =
            fs::exists(rss) ? split(strip(read(rss)), '\n') : Args{};
        Args warnings;
        for (const auto &line : split(run_result.err, '\n')) {
            if (line.contains("warning:") && warnings.size() < 8)
                warnings.push_back(line);
        }
        steps.push_back(j(json::Object{
            {"step", j(name)},
            {"command", j(args)},
            {"log", j(log.string())},
            {"seconds", j(milliseconds(Clock::now() - child.start) / 1000.)},
            {"exit_code", stopped ? json::Value{} : j(double(run_result.code))},
            {"max_rss_kib",
             bytes.empty() ? json::Value{} : j(double(number(bytes.back())))},
            {"warnings", j(warnings)}}));
        if (interrupted)
            throw Interrupted{};
        if (stopped)
            throw TimedOut(name);
        return run_result;
    }

    Discovery discover(const Case &c) {
        Discovery d;
        std::string method = "header", version;
        d.flags = words(c.fallback);
        auto pkg = [&](const Args &args) {
            if (!which("pkg-config").empty()) {
                Args cmd{"pkg-config"};
                append(cmd, args);
                cmd.push_back(c.package);
                return run(cmd, env, root);
            }
            return Result{.code = 127, .out = {}, .err = {}};
        };
        if (!c.package.empty()) {
            auto found = pkg({"--modversion"});
            if (found.code == 0) {
                method = "pkg-config";
                version = strip(found.out);
                d.generate = {"--package=" + c.package};
                d.flags = words(pkg({"--cflags", "--libs"}).out);
            }
        }
        Args roots;
        if (d.generate.empty() && cmake_targets.contains(c.name)) {
            const auto &target = cmake_targets.at(c.name);
            Args candidate{"--cmake-package=" + target[0],
                           "--cmake-target=" + target[1]};
            Args args{s.generator, "--inspect", "--header=" + c.header};
            append(args, candidate);
            auto probe = command(c.name + "-cmake", args);
            if (probe.code == 0) {
                const auto metadata = json::parse(probe.out);
                method = "CMake";
                d.generate = std::move(candidate);
                version = field(metadata.object(), "version");
                d.flags = strings(metadata.find("cflags"));
                append(d.flags, strings(metadata.find("libs")));
                roots = strings(metadata.find("include_dirs"));
            }
        }
        for (const auto &flag : d.flags)
            if (flag.starts_with("-I"))
                roots.push_back(flag.substr(2));
        for (const auto &prefix : prefixes)
            roots.push_back((fs::path(prefix) / "include").string());

        fs::path physical;
        for (const auto &dir : roots) {
            auto candidate = fs::path(dir) / c.header;
            if (fs::is_regular_file(candidate)) {
                physical = candidate;
                break;
            }
        }
        if (physical.empty()) {
            for (const auto &dir : roots) {
                std::error_code ec;
                for (fs::directory_iterator it(dir, ec), end; !ec && it != end;
                     it.increment(ec)) {
                    if (fs::is_regular_file(it->path() / c.header, ec)) {
                        physical = it->path() / c.header;
                        break;
                    }
                    ec.clear();
                }
                if (!physical.empty())
                    break;
            }
        }
        if (method == "header") {
            if (physical.empty()) {
                const bool installed =
                    !c.apt.empty() && !which("dpkg-query").empty() &&
                    run({"dpkg-query", "-W", "-f=${db:Status-Status}", c.apt},
                        env, root)
                            .out == "installed";
                d.status = installed ? "FAIL_DISCOVERY" : missing_dependency;
                return d;
            }
            auto include = physical;
            for (const auto &part : fs::path(c.header)) {
                (void)part;
                include = include.parent_path();
            }
            d.flags.insert(d.flags.begin(), "-I" + include.string());
            d.generate = {physical.string()};
            for (const auto &flag : d.flags) {
                d.generate.push_back(
                    (linker_flag(flag) ? "--lib=" : "--cflag=") + flag);
            }
        }
        libraries[c.name] =
            j(json::Object{{"version", j(version)},
                           {"discovery", j(method)},
                           {"header", j(c.header)},
                           {"resolved_header", j(physical.string())},
                           {"flags", j(d.flags)}});
        return d;
    }

    Discovery generate(const Case &c) {
        auto d = discover(c);
        if (!d.status.empty())
            return d;
        const auto out = root / ("output-" + c.name);
        Args cmd{s.generator,
                 "--compiler=" + s.ast,
                 "--validate=" + compiler,
                 "--require-all",
                 "--force",
                 "--std=" + s.standard,
                 "--name=" + c.name,
                 "--module=" + c.name,
                 "--macros=" + s.macros,
                 "--ast-pch=" + s.pch,
                 "--output=" + out.string(),
                 "--publish"};
        append(cmd, d.generate);
        if (s.macros != "none")
            append(cmd, {"--emit-macro-header", "--emit-compat-header"});
        for (const auto &arg : get(extra, c.name)) {
            cmd.push_back(arg);
            if (arg.starts_with("--lib="))
                d.flags.push_back(arg.substr(6));
        }
        if (c_linkage.contains(c.name)) {
            const auto wrapper = root / (c.name + "-c-linkage.hpp");
            write(wrapper, includes(c));
            cmd.push_back("--header=" + wrapper.string());
        } else {
            auto prefix = prelude(c);
            for (const auto &line : prefix)
                cmd.push_back("--prelude=" + line);
            if (!s.automatic || !prefix.empty() || c.package.empty())
                cmd.push_back("--header=" + c.header);
        }
        auto compare = reference(c);
        if (!compare.empty())
            cmd.push_back("--compare=" + compare);
        auto outcome = command(c.name + "-generate", cmd);
        auto metadata_file = out / "generation.json";
        if (!fs::exists(metadata_file))
            metadata_file = out / ".rejected/generation.json";
        auto library = libraries.at(c.name).object();
        if (fs::exists(metadata_file)) {
            auto metadata = json::parse(read(metadata_file));
            library["generation_report"] = j(metadata_file.string());
            for (const auto *key :
                 {"ast", "validation", "comparison", "options", "package"}) {
                if (auto value = metadata.find(key))
                    library[key] = *value;
            }
        }
        static const std::regex counts(
            R"((\d+) names exported, (\d+) excluded(?:, (\d+) macros exported, (\d+) in \.inc)?)");
        std::smatch match;
        if (std::regex_search(outcome.err, match, counts)) {
            json::Object surface;
            int index = 1;
            for (const auto *key :
                 {"exports", "excluded", "macros", "macro_header"}) {
                surface[key] = match[index].matched
                                   ? j(double(number(match[index].str())))
                                   : json::Value{};
                ++index;
            }
            library["counts"] = j(std::move(surface));
        }
        if (outcome.code != 0) {
            d.status = generation_failure(outcome.err);
        } else if (s.warm) {
            auto warm = root / ("warm-output-" + c.name);
            std::erase(cmd, "--publish");
            std::ranges::replace(cmd, "--output=" + out.string(),
                                 "--output=" + warm.string());
            auto result = command(c.name + "-generate-warm", cmd);
            if (result.code) {
                d.status = generation_failure(result.err);
            } else {
                auto report = warm / "generation.json";
                auto data = json::parse(read(report));
                if (auto ast = data.find("ast"))
                    library["warm_ast"] = *ast;
                library["warm_generation_report"] = j(report.string());
                auto interface = fs::path("modules") / (c.name + ".cppm");
                if (read(out / interface) != read(warm / interface))
                    d.status = "FAIL_PCH_VERIFICATION";
            }
        }
        libraries[c.name] = j(std::move(library));
        return d;
    }

    static std::string generation_failure(const std::string &log) {
        for (const auto &[needle, code] :
             std::vector<std::pair<std::string_view, std::string_view>>{
                 {"interface failed", "FAIL_MODULE_COMPILATION"},
                 {"names failed", "FAIL_IMPORT"},
                 {"importing unit failed", "FAIL_IMPORT"},
                 {"link failed", "FAIL_LINKING"},
                 {"run failed", "FAIL_RUNTIME"},
                 {"header unit failed", "FAIL_INTEROPERABILITY"},
                 {"headers and import in one unit failed",
                  "FAIL_INTEROPERABILITY"},
                 {"ast-pch=verify: the precompiled prefix changed",
                  "FAIL_PCH_VERIFICATION"},
                 {"AST extraction failed", "FAIL_AST_EXTRACTION"},
                 {"no header to build", "FAIL_DISCOVERY"}}) {
            if (log.contains(needle))
                return std::string(code);
        }
        return "FAIL_GENERATION";
    }

    std::string reference(const Case &c) const {
        if (s.references.contains(c.name))
            return s.references.at(c.name);
        const auto system = "/usr/include/vulkan/vulkan.cppm";
        return c.name == "vulkan_hpp" && fs::is_regular_file(system) ? system
                                                                     : "";
    }

    std::pair<std::string, Result> launch(const std::string &step,
                                          const std::string &text,
                                          const Args &extra_flags = {},
                                          const std::string &reuse = "") {
        auto source = root / ((reuse.empty() ? step : reuse) + ".cpp");
        if (reuse.empty())
            write(source, "#!/usr/bin/env -S cxx_execute\n" + text);
        Args args{s.launcher, "--compiler",   compiler,   "--standard",
                  s.standard, "--modules=on", "--jobs=1", "--verbose"};
        append(args, extra_flags);
        args.push_back(source.string());
        auto r = command(step, args);
        std::string status;
        if (r.code != 0) {
            if (r.err.contains("Executing...") ||
                r.out.contains("matrix: main entered"))
                status = "FAIL_RUNTIME";
            else if (r.err.contains("undefined reference") ||
                     r.err.contains("undefined symbol") ||
                     r.err.contains("linker command failed"))
                status = "FAIL_LINKING";
            else
                status = "FAIL_IMPORT";
        }
        return {std::move(status), std::move(r)};
    }

    std::string module_body(const Case &c, const Args &flags) {
        auto text = body(c);
        auto symbols = get(icu_functions, c.name);
        if (symbols.empty())
            return text;
        auto source = root / (c.name + "-expand.cpp");
        write(source, includes(c) + join(symbols, "\n") + "\n");
        Args cmd{compiler};
        for (const auto &flag : flags)
            if (!linker_flag(flag))
                cmd.push_back(flag);
        append(cmd, {"-E", "-P", source.string()});
        auto r = command(c.name + "-expand", cmd);
        auto lines = split(strip(r.out), '\n');
        if (!r.code && lines.size() >= symbols.size()) {
            for (std::size_t i = 0; i < symbols.size(); ++i) {
                text = std::regex_replace(
                    text, std::regex("\\b" + symbols[i] + "\\b"),
                    strip(lines[lines.size() - symbols.size() + i]));
            }
        }
        return text;
    }

    std::string traditional(const Case &c, const Args &flags) {
        auto path = root / "header.cpp";
        write(path, get(support, c.name) + includes(c) + get(fixtures, c.name) +
                        program(body(c)));
        Args cmd{compiler, "-std=" + s.standard};
        for (const auto &flag : flags)
            if (!linker_flag(flag))
                cmd.push_back(flag);
        cmd.push_back(path.string());
        for (const auto &flag : flags) {
            if (linker_flag(flag))
                cmd.push_back(flag);
            if (flag.starts_with("-L/"))
                cmd.push_back("-Wl,-rpath," + flag.substr(2));
        }
        append(cmd, {"-o", "header"});
        if (command("header-build", cmd).code)
            return "FAIL_COMPILE_OR_LINK";
        return command("header-run", {"./header"}).code ? "FAIL_RUNTIME"
                                                        : "PASS";
    }

    std::string single(const Case &c) {
        auto generated = generate(c);
        if (libraries.contains(c.name))
            result["traditional"] = j(traditional(c, generated.flags));
        if (!generated.status.empty())
            return generated.status;
        auto consumer_body = module_body(c, generated.flags);
        auto fixture = get(fixtures, c.name);
        auto std_headers = get(support, c.name);
        auto import = "import " + c.name + ";\n";
        auto main = fixture + program(consumer_body);
        const bool import_is_primary = c.name == "png" || c.name == "opencv4" ||
                                       c.name == "opencv4_no_static";
        auto [status, ignored] = launch("module", std_headers + import + main);
        if (!status.empty())
            return status;
        auto [warm_status, warm] = launch("module-warm", "", {}, "module");
        if (!warm_status.empty())
            return warm_status;
        result["cache_hit"] = j(warm.err.contains("Binary cache: HIT"));
        bool extra_ok = true;

        if (s.macros != "none" && widths.contains(c.name) &&
            widths.at(c.name) != 0) {
            auto width = widths.at(c.name);
            auto source = "#include <stddef.h>\n" + import +
                          "#define PCRE2_CODE_UNIT_WIDTH " +
                          std::to_string(width) + "\n#include <" + c.name +
                          "-compat.inc>\n" + program(pcre_body(width, true));
            auto [aliases, log] = launch("compat-aliases", source);
            result["compat_aliases"] = j(aliases.empty() ? "PASS"s : aliases);
            extra_ok = aliases.empty();
        }
        if (s.macros != "none" && c.name == "zlib") {
            auto [macro, log] = launch(
                "macro-header",
                import + "#include <zlib.inc>\n" +
                    program("z_stream stream{}; return deflateInit(&stream, 1) "
                            "|| deflateEnd(&stream);"));
            result["macro_header"] = j(macro.empty() ? "PASS"s : macro);
            extra_ok = macro.empty();
        }
        if (s.macros != "none" && import_is_primary) {
            const auto probe = c.name == "png"
                ? "png_image image{}; image.width = image.height = 1; "
                  "image.format = PNG_FORMAT_GRAY; return PNG_IMAGE_SIZE(image) != 1;"
                : "cv::Mat image(1, 1, CV_8UC(3)); return image.channels() != 3;";
            auto [macro, log] = launch(
                "macro-header", import + "#include <" + c.name + ".inc>\n" +
                                    program(probe));
            result["macro_header"] = j(macro.empty() ? "PASS"s : macro);
        }
        if (s.reference_run && c.name == "vulkan_hpp" &&
            !reference(c).empty()) {
            const auto dir = root / "official";
            fs::create_directories(dir);
            fs::copy_file(reference(c), dir / "vulkan_hpp.cppm");
            auto [official, log] =
                launch("official-vulkan", std_headers + import + main,
                       {"--module-path", dir.string(), "--package=vulkan"});
            result["reference_functional"] =
                j(official.empty() ? "PASS"s : official);
        }
        if (s.interop) {
            Args flags;
            for (const auto &flag : generated.flags) {
                if (flag.starts_with("-I") || flag.starts_with("-D"))
                    flags.push_back("--cxxflag=" + flag);
            }
            const auto header = includes(c);
            json::Object failures;
            for (const auto &[name, before] :
                 {std::pair{"header_first", header + import},
                  std::pair{"import_first", import + header}}) {
                auto [mixed, log] =
                    launch(name, std_headers + before + main, flags);
                if (!mixed.empty())
                    failures[name] = j(mixed);
            }
            const auto other = root / "other.cpp";
            const auto second = second_unit_probes.contains(c.name)
                                    ? second_unit_probes.at(c.name)
                                    : body(c);
            write(other, std_headers + header + fixture + "int other() {\n" +
                             second + "\nreturn 0;\n}\n");
            append(flags, {"--source", other.string()});
            auto [mixed, log] =
                launch("mixed_units",
                       std_headers + import + "int other();\n" + fixture +
                           program("if (other()) return 1;\n" + consumer_body),
                       flags);
            if (!mixed.empty())
                failures["mixed_units"] = j(mixed);
            if (!failures.empty()) {
                result["interoperability_failures"] = j(std::move(failures));
                if (!import_is_primary)
                    return "FAIL_INTEROPERABILITY";
            }
        }
        return extra_ok && !consumer_body.empty() &&
                       (import_is_primary || field(result, "traditional") == "PASS")
                   ? "PASS"
                   : "PARTIAL_PASS";
    }

    std::string group(const std::string &name) {
        std::string imports, declarations, all_bodies;
        std::set<std::string> headers;
        bool functional = true;
        for (const auto &member : groups.at(name)) {
            const auto &c = find(member);
            auto d = generate(c);
            if (!d.status.empty()) {
                result["failed_member"] = j(member);
                return d.status;
            }
            headers.insert(get(support, member));
            imports += "import " + member + ";\n";
            declarations += get(fixtures, member);
            auto snippet = module_body(c, d.flags);
            functional &= !snippet.empty();
            if (!snippet.empty())
                all_bodies += "if ([]() -> int {\n" + snippet +
                              "\nreturn 0;\n}()) return 1;\n";
        }
        std::string alias_result;
        if (name == "pcre2_combined") {
            write(root / "pcre2.cppm",
                  "export module pcre2;\nexport import pcre2_8b;\n");
            alias_result = launch("default-reexport",
                                  "import pcre2;\n" + program(pcre_body(8)))
                               .first;
            result["default_reexport"] =
                j(alias_result.empty() ? "PASS"s : alias_result);
        }
        auto [status, log] = launch(
            "combined", join(Args(headers.begin(), headers.end()), "") +
                            imports + declarations + program(all_bodies));
        if (!status.empty())
            return status;
        if (!alias_result.empty())
            return alias_result;
        if (name == "pcre2_combined" && s.macros == "constants,types") {
            auto [collision, output] = launch(
                "combined-generic-constant",
                imports + "static_assert(PCRE2_MAJOR > 0);\nint main() {}\n");
            result["generic_constant_collision"] =
                j(output.err.contains("ambiguous") ? "AMBIGUOUS"s
                  : output.err.contains("attached to named module")
                      ? "MODULE_ATTACHMENT_CONFLICT"s
                  : collision.empty()              ? "RESOLVED"s
                                                   : collision);
            auto [compat, compat_log] = launch(
                "combined-selected-width",
                "#include <stddef.h>\n" + imports +
                    "#define PCRE2_CODE_UNIT_WIDTH 8\n"
                    "#include <pcre2_8b-compat.inc>\n"
                    "static_assert(PCRE2_MAJOR > 0);\n" +
                    program(pcre_body(8, true)));
            result["combined_compat_selected_width"] =
                j(compat.empty() ? "PASS"s : compat);
            if (!compat.empty())
                return "PARTIAL_PASS";
        }
        return functional ? "PASS" : "PARTIAL_PASS";
    }
};

bool failed(const std::string &status) {
    return status.starts_with("FAIL") || status == "TIMEOUT";
}

void reports(const fs::path &root, const std::vector<Driver> &drivers,
             const std::vector<json::Object> &rows) {
    json::Array compilers;
    for (const auto &d : drivers) {
        compilers.push_back(
            j(json::Object{{"path", j(d.path)}, {"version", j(d.version)}}));
    }
    std::set<std::string> missing;
    std::ostringstream markdown;
    markdown << "# Real library module compatibility\n\n"
             << "| Case | Library version | Compiler | Discovery | Result | "
                "Generation s | Peak RSS MiB |\n"
             << "|---|---|---|---|---|---:|---:|\n";
    Args json_rows;
    for (const auto &r : rows) {
        json_rows.push_back(render(j(r)));
        auto status = field(r, "status");
        if (status == missing_dependency) {
            for (const auto &apt : strings(&r.at("apt")))
                missing.insert(apt);
        }
        Args versions, discovery;
        for (const auto &[name, value] : r.at("libraries").object()) {
            (void)name;
            auto version = field(value.object(), "version");
            if (!version.empty())
                versions.push_back(version);
            auto method = field(value.object(), "discovery");
            if (!method.empty())
                discovery.push_back(method);
        }
        double elapsed = 0, peak = 0;
        for (const auto &step : r.at("steps").array()) {
            if (!field(step.object(), "step").ends_with("-generate"))
                continue;
            if (auto t = std::get_if<double>(&step.object().at("seconds").data))
                elapsed += *t;
            if (auto rss =
                    std::get_if<double>(&step.object().at("max_rss_kib").data))
                peak = std::max(peak, *rss);
        }
        markdown << "| " << field(r, "name") << " | " << join(versions, ", ")
                 << " | " << field(r, "compiler_version") << " | "
                 << join(discovery, ", ") << " | " << status << " | "
                 << std::fixed << std::setprecision(1) << elapsed << " | "
                 << std::setprecision(0) << peak / 1024. << " |\n";
    }
    Args missing_apt(missing.begin(), missing.end());
    if (!missing.empty())
        markdown << "\nMissing APT dependencies\n\n`apt install "
                 << join(missing_apt, " ") << "`\n";
    write(root / "report.md", markdown.str());
    write(root / "report.json",
          "{\n  \"schema_version\": 1,\n  \"compilers\": " +
              render(j(compilers)) + ",\n  \"missing_apt\": " +
              render(j(missing_apt)) + ",\n  \"results\": [\n    " +
              join(json_rows, ",\n    ") + "\n  ]\n}\n");
}

int workers(int requested) {
    cpu_set_t affinity;
    const auto cpus = ::sched_getaffinity(0, sizeof affinity, &affinity) == 0
                          ? CPU_COUNT(&affinity)
                          : 1;
    std::ifstream memory("/proc/meminfo");
    unsigned long long available = 0;
    for (std::string line; std::getline(memory, line);) {
        if (!line.starts_with("MemAvailable:"))
            continue;
        std::istringstream(line.substr(13)) >> available;
        break;
    }
    unsigned long long limit = 0, used = 0;
    if (std::ifstream("/sys/fs/cgroup/memory.max") >> limit) {
        std::ifstream("/sys/fs/cgroup/memory.current") >> used;
        available =
            std::min(available, (limit > used ? limit - used : 0) / 1024);
    }
    return std::max(
        1, std::min({requested, cpus, int(available / (3 * 1024 * 1024))}));
}
} // namespace

int main(int argc, char **argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        usage();
        return 0;
    }
    try {
        auto s = settings(argc, argv);
        auto home = fs::path(environment().at("HOME"));
        const auto cases =
            load_catalog(fs::path(__FILE__).parent_path() / "catalog.tsv");
        auto drivers = inventory(home);
        if (s.ast.empty()) {
            Driver best;
            for (const auto &driver : drivers) {
                if (driver.clang && driver.major > best.major)
                    best = driver;
            }
            s.ast = best.path;
        } else {
            s.ast = which(s.ast);
        }
        require(!s.ast.empty(), "A Clang AST driver is required.");
        if (s.drivers.empty())
            s.drivers.push_back(s.ast);
        require(!which("/usr/bin/time").empty(),
                "GNU time is required for peak memory measurement.");
        if (s.root.empty())
            s.root = temporary(fs::temp_directory_path(), "cxx-library-matrix");
        fs::create_directories(s.root);
        std::cout << "Artifacts: " << s.root.string() << std::endl;
        for (int sig : {SIGINT, SIGTERM, SIGHUP})
            ::signal(sig, stop);
        std::vector<std::pair<std::string, std::string>> pairs;
        if (!s.rerun.empty()) {
            auto previous = json::parse(read(s.rerun));
            auto rows = previous.find("results");
            require(rows && rows->is_array(), "Invalid previous report.");
            for (const auto &row : rows->array()) {
                const auto &object = row.object();
                auto status = field(object, "status");
                if (failed(status) || status == "INTERRUPTED") {
                    pairs.emplace_back(field(object, "name"),
                                       field(object, "compiler"));
                }
            }
        } else {
            Args names;
            for (const auto &c : cases) {
                if ((s.cases.empty() ||
                     std::ranges::find(s.cases, c.name) != s.cases.end()) &&
                    (s.categories.empty() ||
                     std::ranges::find(s.categories, c.category) !=
                         s.categories.end())) {
                    names.push_back(c.name);
                }
            }
            if (s.categories.empty()) {
                for (const auto &[name, members] : groups) {
                    (void)members;
                    if (s.cases.empty() ||
                        std::ranges::find(s.cases, name) != s.cases.end())
                        names.push_back(name);
                }
            }
            for (const auto &name : s.cases) {
                require(groups.contains(name) ||
                            std::ranges::find(cases, name, &Case::name) !=
                                cases.end(),
                        "Unknown case " + name);
            }
            for (const auto &name : names)
                for (const auto &driver : s.drivers)
                    pairs.emplace_back(name, driver);
        }
        require(!pairs.empty(), "No tests selected.");
        std::map<std::string, Driver> selected;
        for (const auto &[name, path] : pairs) {
            (void)name;
            if (selected.contains(path))
                continue;
            auto driver = identify(path);
            if (driver.major >= (driver.clang ? 18 : 14) &&
                run({driver.path, "-std=" + s.standard, "-fsyntax-only", "-x",
                     "c++", "/dev/null"})
                        .code == 0) {
                selected.emplace(path, std::move(driver));
            } else {
                selected.emplace(path, Driver{});
            }
        }
        std::vector<json::Object> rows(pairs.size());
        std::atomic_size_t next{0};
        const auto count = std::min(std::size_t(workers(s.jobs)), pairs.size());
        std::cout << "Workers: " << count << std::endl;
        {
            std::vector<std::jthread> pool;
            for (std::size_t k = 0; k < count; ++k) {
                pool.emplace_back([&] {
                    for (std::size_t i;
                         (i = next.fetch_add(1)) < pairs.size();) {
                        const auto &[name, path] = pairs[i];
                        const auto &driver = selected.at(path);
                        if (interrupted || driver.path.empty()) {
                            rows[i] = {{"name", j(name)},
                                       {"compiler", j(path)},
                                       {"compiler_version", j(path)},
                                       {"status", j(std::string(
                                           interrupted ? "INTERRUPTED" : unsupported_compiler))},
                                       {"libraries", j(json::Object{})},
                                       {"steps", j(json::Array{})},
                                       {"apt", j(Args{})}};
                        } else {
                            try {
                                rows[i] = Probe(s, driver, name, cases, home)
                                              .finish(name);
                            } catch (const std::exception &error) {
                                rows[i] = {
                                    {"name", j(name)},
                                    {"compiler", j(path)},
                                    {"compiler_version", j(driver.version)},
                                    {"detail", j(std::string(error.what()))},
                                    {"status", j("FAIL_HARNESS"s)},
                                    {"libraries", j(json::Object{})},
                                    {"steps", j(json::Array{})},
                                    {"apt", j(Args{})}};
                            }
                        }
                    }
                });
            }
        }
        reports(s.root, drivers, rows);
        std::cout << (s.root / "report.md").string() << '\n';
        if (interrupted)
            return 130;
        return !s.allow_failures &&
               std::ranges::any_of(rows, [](const auto &r) {
                   return failed(field(r, "status"));
               });
    } catch (const std::exception &error) {
        std::cerr << "library matrix: " << error.what() << '\n';
        return 2;
    }
}
