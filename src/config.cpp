#include "cxx_execute.hpp"
#include <charconv>
#include <fstream>
#include <optional>
#include <sstream>
#include <tuple>

namespace cxx {
namespace {
std::string parse_string(std::string_view text, std::size_t &i) {
    if (i >= text.size() || (text[i] != '"' && text[i] != '\'')) {
        throw Error("expected quoted string");
    }

    char quote = text[i++];
    std::string out;
    while (i < text.size()) {
        char c = text[i++];
        if (c == quote) {
            return out;
        }
        if (c == '\\' && quote == '"') {
            if (i == text.size()) {
                throw Error("trailing escape");
            }
            c = text[i++];
            switch (c) {
            case 'n':
                out += '\n';
                break;
            case 'r':
                out += '\r';
                break;
            case 't':
                out += '\t';
                break;
            case '\\':
            case '"':
                out += c;
                break;
            default:
                throw Error("unsupported string escape");
            }
        } else {
            out += c;
        }
    }
    throw Error("unterminated string");
}

void space(std::string_view text, std::size_t &i) {
    while (i < text.size() &&
           (text[i] == ' ' || text[i] == '\t' || text[i] == '\r')) {
        ++i;
    }
}

void finish(std::string_view text, std::size_t i) {
    space(text, i);
    if (i < text.size() && text[i] != '#') {
        throw Error("unexpected characters after value");
    }
}

std::string scalar(std::string_view text) {
    std::size_t i = 0;
    space(text, i);
    auto value = parse_string(text, i);
    finish(text, i);
    return value;
}

Strings array(std::string_view text) {
    std::size_t i = 0;
    space(text, i);
    if (i == text.size() || text[i] != '[') {
        throw Error("expected array of quoted strings");
    }

    ++i;
    Strings result;
    for (;;) {
        space(text, i);
        if (i < text.size() && text[i] == ']') {
            finish(text, i + 1);
            return result;
        }
        result.push_back(parse_string(text, i));
        space(text, i);
        if (i < text.size() && text[i] == ',') {
            ++i;
            continue;
        }
        if (i < text.size() && text[i] == ']') {
            finish(text, i + 1);
            return result;
        }
        throw Error("expected ',' or ']' in array");
    }
}

} // namespace

CacheMode parse_cache_mode(std::string_view value) {
    if (value == "off") {
        return CacheMode::Off;
    }
    if (value == "exists") {
        return CacheMode::Exists;
    }
    if (value == "source") {
        return CacheMode::Source;
    }
    if (value == "strict") {
        return CacheMode::Strict;
    }
    throw Error("cache must be off, exists, source or strict");
}

FeaturePolicy parse_feature_policy(std::string_view name,
                                   std::string_view value) {
    if (value == "true" || value == "on") {
        return FeaturePolicy::Enabled;
    }
    if (value == "false" || value == "off") {
        return FeaturePolicy::Disabled;
    }
    if (value == "auto") {
        return FeaturePolicy::Automatic;
    }
    throw Error(std::string(name) + " must be on, off or auto");
}

std::string_view cache_mode_name(CacheMode mode) {
    switch (mode) {
    case CacheMode::Off:
        return "off";
    case CacheMode::Exists:
        return "exists";
    case CacheMode::Source:
        return "source";
    case CacheMode::Strict:
        return "strict";
    }
    return "source";
}

namespace {
// "auto" (0) or 1..256.
unsigned parse_jobs(std::string_view value) {
    if (value == "auto") {
        return 0;
    }
    unsigned n = 0;
    auto [end, err] =
        std::from_chars(value.data(), value.data() + value.size(), n);
    if (err != std::errc{} || end != value.data() + value.size() || n == 0 ||
        n > 256) {
        throw Error("jobs must be auto or an integer from 1 to 256");
    }
    return n;
}

void merge(Flags &a, const Flags &b) {
    append(a.cpp, b.cpp);
    append(a.cxx, b.cxx);
    append(a.ld, b.ld);
    append(a.libs, b.libs);
    if (!b.ordered.empty()) {
        append(a.ordered, b.ordered);
    } else {
        append(a.ordered, b.cpp);
        append(a.ordered, b.cxx);
    }
}

// A boolean policy as written in a configuration file.
bool boolean(const std::string &key, std::string value) {
    value = trim(value.substr(0, value.find('#')));
    if (value != "true" && value != "false") {
        throw Error(key + " must be true or false");
    }
    return value == "true";
}

std::string word(std::string value) {
    value = trim(value.substr(0, value.find('#')));
    return value.starts_with('"') ? scalar(value) : value;
}

bool artifacts_placement(std::string_view value) {
    if (value == "global") {
        return false;
    }
    if (value == "workspace") {
        return true;
    }
    throw Error("artifacts must be global or workspace");
}

// Explicit settings, applied after both configuration files and the command
// line: unset ones keep the defaults.
struct Policies {
    std::optional<FeaturePolicy> tracking, modules, auto_link;
    std::optional<bool> compile_commands, workspace_artifacts;
};

void config(const fs::path &path, Options &out, bool local,
            Policies &policies) {
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        if (ec) {
            throw Error("cannot access config " + path.string());
        }
        return;
    }

    std::istringstream input(read_file(path));
    std::string line;
    unsigned number = 0;
    std::set<std::string> seen;
    Flags flags;
    while (std::getline(input, line)) {
        ++number;
        try {
            auto cleaned = trim(line);
            if (cleaned.empty() || cleaned[0] == '#') {
                continue;
            }

            auto eq = cleaned.find('=');
            if (eq == std::string::npos) {
                throw Error("expected key = value");
            }
            auto key = trim(cleaned.substr(0, eq));
            auto value = trim(cleaned.substr(eq + 1));
            if (!seen.insert(key).second) {
                throw Error("duplicate key: " + key);
            }

            if (key == "compiler") {
                out.compiler = scalar(value);
            } else if (key == "standard") {
                out.standard = scalar(value);
                out.standard_explicit = true;
            } else if (key == "optimization") {
                out.optimization = scalar(value);
            } else if (key == "pch_header") {
                auto header = scalar(value);
                out.pch_header =
                    header.empty()
                        ? ""
                        : cxx::absolute(path.parent_path() / header).string();
            } else if (key == "workspace") {
                if (!local) {
                    throw Error("workspace is only allowed in script "
                                "configuration");
                }
                auto directory = scalar(value);
                out.workspace =
                    directory.empty()
                        ? ""
                        : cxx::absolute(path.parent_path() / directory)
                              .string();
            } else if (key == "cppflags") {
                flags.cpp = array(value);
            } else if (key == "cxxflags") {
                flags.cxx = array(value);
            } else if (key == "ldflags") {
                flags.ld = array(value);
            } else if (key == "ldlibs") {
                flags.libs = array(value);
            } else if (key == "pch" ||
                       key == "validate_external_dependencies") {
                value = trim(value.substr(0, value.find('#')));
                if (value != "true" && value != "false") {
                    throw Error(key + " must be true or false");
                }
                if (key == "pch") {
                    out.pch = value == "true";
                } else {
                    // Former name of cache = strict | source.
                    out.cache_mode =
                        value == "true" ? CacheMode::Strict : CacheMode::Source;
                }
            } else if (key == "dependency_tracking") {
                policies.tracking = parse_feature_policy(key, word(value));
            } else if (key == "auto_link") {
                policies.auto_link = parse_feature_policy(key, word(value));
            } else if (key == "module_paths") {
                // Relative to the configuration file's directory.
                for (const auto &directory : array(value)) {
                    if (directory.empty()) {
                        throw Error("empty module path");
                    }
                    (local ? out.module_paths_script : out.module_paths_config)
                        .push_back(cxx::absolute(path.parent_path() / directory)
                                       .lexically_normal()
                                       .string());
                }
            } else if (key == "default_module_paths") {
                out.default_module_paths = boolean(key, value);
            } else if (key == "modules") {
                policies.modules = parse_feature_policy(key, word(value));
            } else if (key == "compile_commands") {
                policies.compile_commands = boolean(key, value);
            } else if (key == "artifacts") {
                policies.workspace_artifacts = artifacts_placement(word(value));
            } else if (key == "packages") {
                for (auto &module : array(value)) {
                    if (module.empty() || module.starts_with('-')) {
                        throw Error("invalid pkg-config module: " + module);
                    }
                    out.packages.push_back(std::move(module));
                }
            } else if (key == "sources") {
                if (!local) {
                    throw Error("sources is only allowed in script "
                                "configuration");
                }
                for (const auto &source : array(value)) {
                    if (source.empty()) {
                        throw Error("empty source path");
                    }
                    out.sources.push_back(
                        cxx::absolute(path.parent_path() / source).string());
                }
            } else if (key == "cache") {
                value = trim(value.substr(0, value.find('#')));
                out.cache_mode = parse_cache_mode(
                    value.starts_with('"') ? scalar(value) : value);
            } else if (key == "jobs") {
                value = trim(value.substr(0, value.find('#')));
                out.jobs =
                    parse_jobs(value.starts_with('"') ? scalar(value) : value);
            } else if (key == "cache_size_mb") {
                if (local) {
                    throw Error("cache_size_mb is only allowed in global "
                                "configuration");
                }
                value = trim(value.substr(0, value.find('#')));
                std::uint64_t n = 0;
                auto [end, err] = std::from_chars(
                    value.data(), value.data() + value.size(), n);
                if (err != std::errc{} || end != value.data() + value.size() ||
                    n > 1024ULL * 1024 * 1024) {
                    throw Error("invalid cache_size_mb");
                }
                out.cache_limit = n * 1024 * 1024;
            } else {
                throw Error("unknown key: " + key);
            }
        } catch (const Error &e) {
            throw Error(path.string() + ":" + std::to_string(number) + ": " +
                        e.what());
        }
    }

    merge(out.flags, flags);
}

} // namespace

Options options(int argc, char **argv) {
    Options cli;
    Flags flags;
    std::optional<bool> pch;
    std::optional<unsigned> cli_jobs;
    std::optional<CacheMode> cli_cache;
    std::string scan_option;
    Policies cli_policies;
    Strings cli_sources, cli_packages, cli_module_paths;
    std::string cli_for_script; // modules --script FILE
    bool no_default_module_paths = false;
    bool default_pch = false;
    bool ended = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (!ended && arg == "--") {
            ended = true;
            continue;
        }
        if (!ended && arg.starts_with('-')) {
            auto eq = arg.find('=');
            auto name = arg.substr(0, eq);
            auto value = [&]() -> std::string {
                if (eq != std::string::npos) {
                    return arg.substr(eq + 1);
                }
                if (++i >= argc) {
                    throw Error("missing value for " + name);
                }
                return argv[i];
            };
            if (name == "--compiler") {
                cli.compiler = value();
            } else if (name == "--pch") {
                cli.pch_header = cxx::absolute(value()).string();
                default_pch = false;
                pch = true;
            } else if (name == "--cppflag") {
                auto v = value();
                flags.cpp.push_back(v);
                flags.ordered.push_back(v);
            } else if (name == "--cxxflag") {
                auto v = value();
                flags.cxx.push_back(v);
                flags.ordered.push_back(v);
            } else if (name == "--jobs") {
                cli_jobs = parse_jobs(value());
            } else if (name == "--cache") {
                cli_cache = parse_cache_mode(value());
            } else if (name == "--workspace") {
                auto directory = value();
                if (directory.empty()) {
                    throw Error("--workspace requires a directory");
                }
                cli.workspace = cxx::absolute(directory).string();
            } else if (name == "--format") {
                cli.format = value();
                scan_option = name;
            } else if (name == "--backend") {
                cli.backend = value();
                scan_option = name;
            } else if (name == "--package") {
                auto module = value();
                if (module.empty() || module.starts_with('-')) {
                    throw Error("invalid pkg-config module: " + module);
                }
                cli_packages.push_back(module);
            } else if (name == "--source") {
                auto source = value();
                if (source.empty()) {
                    throw Error("--source requires a file");
                }
                cli_sources.push_back(cxx::absolute(source).string());
            } else if (name == "--artifacts") {
                cli_policies.workspace_artifacts = artifacts_placement(value());
            } else if ((name == "--modules" ||
                        name == "--dependency-tracking" ||
                        name == "--auto-link") &&
                       eq != std::string::npos) {
                // --modules=on|off|auto (without a value: on).
                (name == "--modules"     ? cli_policies.modules
                 : name == "--auto-link" ? cli_policies.auto_link
                                         : cli_policies.tracking) =
                    parse_feature_policy(name, value());
            } else if (name == "--module-path") {
                auto directory = value();
                if (directory.empty()) {
                    throw Error("--module-path requires a directory");
                }
                cli_module_paths.push_back(
                    cxx::absolute(directory).lexically_normal().string());
            } else if (name == "--script") {
                cli_for_script = cxx::absolute(value()).string();
                scan_option = name;
            } else if (name == "--ldflag") {
                flags.ld.push_back(value());
            } else if (name == "--lib") {
                flags.libs.push_back(value());
            } else {
                if (eq != std::string::npos) {
                    throw Error("option does not take a value: " + name);
                }
                if (name == "--no-pch") {
                    pch = false;
                } else if (name == "--pch-default") {
                    pch = true;
                    default_pch = true;
                    cli.pch_header.clear();
                } else if (name == "--time-trace") {
                    cli.time_trace = true;
                } else if (name == "--rebuild") {
                    cli.rebuild = true;
                } else if (name == "--rebuild-pch") {
                    cli.rebuild_pch = cli.rebuild = true;
                    if (!pch.has_value()) {
                        pch = true;
                    }
                } else if (name == "--resolve") {
                    cli.resolve_packages = true;
                    scan_option = name;
                } else if (name == "--static") {
                    cli.static_link = true;
                } else if (name == "--dependency-tracking" ||
                           name == "--no-dependency-tracking") {
                    cli_policies.tracking = name.starts_with("--no-")
                                                ? FeaturePolicy::Disabled
                                                : FeaturePolicy::Enabled;
                } else if (name == "--auto-link" || name == "--no-auto-link") {
                    cli_policies.auto_link = name.starts_with("--no-")
                                                 ? FeaturePolicy::Disabled
                                                 : FeaturePolicy::Enabled;
                } else if (name == "--no-default-module-paths") {
                    no_default_module_paths = true;
                } else if (name == "--modules" || name == "--no-modules") {
                    cli_policies.modules = name.starts_with("--no-")
                                               ? FeaturePolicy::Disabled
                                               : FeaturePolicy::Enabled;
                } else if (name == "--compile-commands" ||
                           name == "--no-compile-commands") {
                    cli_policies.compile_commands = !name.starts_with("--no-");
                } else if (name == "--no-scan-cache") {
                    cli.scan_cache = false;
                    scan_option = name;
                } else if (name == "--verbose") {
                    cli.verbose = true;
                } else if (name == "--timings") {
                    cli.timings = true;
                } else if (name == "--metrics") {
                    cli.metrics = true;
                } else if (name == "--help" || name == "-h") {
                    cli.action = "help";
                    return cli;
                } else if (name == "--version") {
                    cli.action = "version";
                    return cli;
                } else {
                    throw Error("unknown option: " + name);
                }
            }
        } else {
            const bool subcommand = cli.action == "scan" ||
                                    cli.action == "packages" ||
                                    cli.action == "modules";
            if (subcommand) {
                cli.inputs.push_back(arg);
                continue;
            }
            // Subcommands only as the first positional argument: a script
            // named "scan" still runs as "cxx_execute -- scan".
            if (!ended &&
                (arg == "scan" || arg == "packages" || arg == "modules")) {
                cli.action = arg;
                continue;
            }
            if (!ended && arg == "cache") {
                const std::string sub = ++i < argc ? argv[i] : "";
                if (sub != "stats" && sub != "clean" &&
                    sub != "clean-workspace") {
                    throw Error("expected cache stats, cache clean or cache "
                                "clean-workspace [DIR]");
                }
                cli.action = sub;
                if (sub == "clean-workspace" && i + 1 < argc) {
                    cli.workspace = cxx::absolute(argv[++i]).string();
                }
                if (++i != argc) {
                    throw Error("unexpected argument after cache subcommand");
                }
                break;
            }
            cli.script = arg;
            for (++i; i < argc; ++i) {
                cli.program_args.emplace_back(argv[i]);
            }
            break;
        }
    }

    if (cli.script.empty() && cli.action == "run") {
        throw Error("a script is required; use --help");
    }
    if (!scan_option.empty() && cli.action != "scan" &&
        cli.action != "packages" && cli.action != "modules") {
        throw Error(scan_option +
                    " is only valid with scan, packages or modules");
    }
    if (!cli_for_script.empty() && cli.action != "modules") {
        throw Error("--script is only valid with modules");
    }
    if (cli.action == "scan") {
        if (cli.inputs.empty()) {
            throw Error("scan requires at least one source file");
        }
        if (cli.format != "text" && cli.format != "json" &&
            cli.format != "dot") {
            throw Error("format must be text, json or dot");
        }
        // Configuration and the quote search path come from the first unit.
        cli.script = cli.inputs.front();
    }
    if (cli.action == "packages" && cli.inputs.empty()) {
        throw Error("packages requires find, resolve or refresh");
    }
    if (cli.action == "modules") {
        if (cli.inputs.empty()) {
            throw Error("modules requires paths, capabilities, find, list or "
                        "refresh");
        }
        // The search path and configuration of a script (its directory
        // first), otherwise of the working directory.
        cli.script = cli_for_script;
    }

    Options out;
    Policies policies;
    config(xdg("XDG_CONFIG_HOME", ".config") / "cxx_execute/config.conf", out,
           false, policies);
    if (!cli.script.empty()) {
        config(cxx::absolute(cli.script + ".cxx.conf"), out, true, policies);
    }
    for (auto [setting, cli_setting] :
         {std::pair{&policies.tracking, &cli_policies.tracking},
          std::pair{&policies.modules, &cli_policies.modules},
          std::pair{&policies.auto_link, &cli_policies.auto_link}}) {
        if (cli_setting->has_value()) {
            *setting = *cli_setting;
        }
    }
    for (auto [setting, cli_setting] :
         {std::pair{&policies.compile_commands, &cli_policies.compile_commands},
          std::pair{&policies.workspace_artifacts,
                    &cli_policies.workspace_artifacts}}) {
        if (cli_setting->has_value()) {
            *setting = *cli_setting;
        }
    }

    auto cxx = env("CXX");
    if (!cxx.empty()) {
        auto parts = split_args(cxx);
        if (parts.empty() || parts[0].empty()) {
            throw Error("CXX has no executable");
        }
        out.compiler = parts[0];
        out.compiler_args.assign(parts.begin() + 1, parts.end());
    }
    if (!cli.compiler.empty()) {
        out.compiler = cli.compiler;
        out.compiler_args.clear();
    }

    Flags environment;
    environment.cpp = split_args(env("CPPFLAGS"));
    environment.cxx = split_args(env("CXXFLAGS"));
    environment.ld = split_args(env("LDFLAGS"));
    environment.libs = split_args(env("LDLIBS"));
    if (!out.compiler_args.empty() &&
        out.compiler_args.front().starts_with('-')) {
        environment.ordered = out.compiler_args;
        out.compiler_args.clear();
        append(environment.ordered, environment.cpp);
        append(environment.ordered, environment.cxx);
    }
    merge(out.flags, environment);
    merge(out.flags, flags);

    if (!cli.pch_header.empty()) {
        out.pch_header = cli.pch_header;
    } else if (default_pch) {
        out.pch_header.clear();
    }
    if (pch) {
        out.pch = *pch;
    }
    if (cli_jobs) {
        out.jobs = *cli_jobs;
    }
    if (cli_cache) {
        out.cache_mode = *cli_cache;
    }
    out.validate_external_dependencies = out.cache_mode == CacheMode::Strict;
    if (!cli.workspace.empty()) {
        out.workspace = cli.workspace;
    }

    out.action = cli.action;
    out.script = cli.script;
    out.program_args = cli.program_args;
    out.verbose = cli.verbose;
    out.timings = cli.timings;
    out.metrics = cli.metrics;
    out.time_trace = cli.time_trace;
    out.rebuild = cli.rebuild;
    out.rebuild_pch = cli.rebuild_pch;
    out.inputs = cli.inputs;
    out.format = cli.format;
    out.backend = cli.backend;
    // Packages and sources accumulate: configuration first, then the
    // command line.
    append(out.packages, cli_packages);
    append(out.sources, cli_sources);
    out.resolve_packages = cli.resolve_packages;
    out.static_link = cli.static_link;
    out.scan_cache = cli.scan_cache;
    out.module_paths_cli = cli_module_paths;
    if (no_default_module_paths) {
        out.default_module_paths = false;
    }

    if (out.rebuild_pch && !out.pch) {
        throw Error("--rebuild-pch conflicts with disabled PCH");
    }

    // Policies: independent, except where one needs another's evidence.
    const auto tracking = policies.tracking.value_or(FeaturePolicy::Automatic);
    out.modules_policy = policies.modules.value_or(FeaturePolicy::Automatic);
    out.auto_link_policy =
        policies.auto_link.value_or(FeaturePolicy::Automatic);
    for (auto *policy : {&out.modules_policy, &out.auto_link_policy}) {
        if (*policy == FeaturePolicy::Automatic &&
            tracking == FeaturePolicy::Disabled) {
            // Both need a scan: refusing it leaves only the plain build.
            *policy = FeaturePolicy::Disabled;
        }
    }
    out.auto_link = out.auto_link_policy == FeaturePolicy::Enabled;
    out.modules = out.modules_policy == FeaturePolicy::Enabled;
    out.compile_commands = policies.compile_commands.value_or(false);
    out.workspace_artifacts = policies.workspace_artifacts.value_or(false);
    for (auto [enabled, name, reason] :
         {std::tuple{out.modules, "modules",
                     "module units must be scanned to order their builds"},
          std::tuple{out.auto_link, "auto_link",
                     "libraries are chosen from the headers a scan "
                     "observes"}}) {
        if (enabled && tracking == FeaturePolicy::Disabled) {
            throw Error(std::string(name) +
                        " = true requires dependency_tracking (" + reason +
                        "); remove dependency_tracking = false or "
                        "--no-dependency-tracking");
        }
    }
    out.dependency_tracking = tracking == FeaturePolicy::Enabled ||
                              (tracking == FeaturePolicy::Automatic &&
                               (out.auto_link || out.modules));
    if (out.modules && out.pch) {
        throw Error("modules cannot be combined with a PCH: a prefix header "
                    "cannot precede a module declaration (and GCC ignores "
                    "PCHs under -fmodules-ts); use --no-pch or import a "
                    "module instead");
    }
    if (out.action == "run" && out.pch && !out.sources.empty()) {
        throw Error("a PCH applies to a single-unit script: with sources "
                    "each unit is compiled on its own and the prefix would "
                    "change what every unit means; use --no-pch (or "
                    "pch = false)");
    }
    if (out.action == "run") {
        for (const auto &source : out.sources) {
            if (source == cxx::absolute(out.script).string()) {
                throw Error("the script is already a translation unit: " +
                            source);
            }
        }
        // auto_link = auto may never look for packages: --static needs
        // them selected, or auto-link on.
        if (out.static_link && out.packages.empty() && !out.auto_link) {
            throw Error("--static selects static package metadata: it needs "
                        "packages or auto_link (use --ldflag=-static to "
                        "link statically)");
        }
    }
    if (out.standard.empty() || out.optimization.empty()) {
        throw Error("standard and optimization cannot be empty");
    }

    return out;
}

std::string help() {
    return R"(cxx_execute 0.1.0 — execute C++ scripts on Linux
Usage: cxx_execute [options] [--] script.cpp [program arguments...]
       cxx_execute cache stats|clean|clean-workspace [DIR]
       cxx_execute scan [options] source.cpp...
       cxx_execute packages find HEADER... | resolve MODULE... | refresh

  --compiler PATH       C++ compiler (otherwise CXX, config, or PATH)
  --cppflag ARG         Append a preprocessing argument (repeatable)
  --cxxflag ARG         Append a C++ argument (repeatable)
  --ldflag ARG          Append a link argument (repeatable)
  --lib ARG             Append a library argument (repeatable)
  --pch HEADER          Use a custom prefix header
  --pch-default         Enable the built-in prefix header
  --no-pch              Disable the prefix header (default)
  --cache MODE          Binary reuse: off (always compile), exists (run the
                        last build of this script without checking it),
                        source (default: same source and options), strict
                        (also revalidate headers, libraries, toolchain)
  --rebuild             Force script compilation
  --rebuild-pch         Enable and rebuild PCH, then compile the script
  --jobs N|auto         Concurrency for discovery, hashing and validation
                        (default: auto)
  --workspace DIR       Workspace root for local build artifacts
                        (default: the script's directory; .cxxexecute/ is
                        created there only when an artifact needs it)
  --verbose             Explain decisions (and the build plan) on stderr
  --time-trace          Profile the units this run compiles (Clang:
                        -ftime-trace, kept in the cache's profiles/; GCC:
                        -ftime-report on stderr); --rebuild for all

Build policies (config keys dependency_tracking, auto_link, modules,
compile_commands, artifacts, packages, sources; off by default, except
modules and dependency_tracking: auto):
  --dependency-tracking[=on|off|auto]
                        Scan the units before building (--no-... to refuse;
                        auto: when modules or auto_link need it)
  --auto-link           Link the packages owning the headers the units
                        include (implies tracking)
  --modules[=on|off|auto]
                        Build the named modules the units declare and
                        import, including std with Clang and libc++
                        (implies tracking; not with a PCH). auto: when a
                        unit declares or imports modules (--no-modules:
                        off)
  --package MODULE      Use a pkg-config module's flags (repeatable)
  --static              Use static-linking package metadata
  --source FILE         Another translation unit (repeatable)
  --artifacts global|workspace
                        Keep objects and module interfaces in the user cache
                        (default) or in <workspace>/.cxxexecute
  --compile-commands    Write .cxxexecute/compile_commands.json on builds

Dependency inspection (never runs the program):
  scan                  Report the dependencies of the given units
  --format text|json|dot
  --backend auto|legacy|gcc|clang
                        auto: preprocessor (-M -MG) unless the unit declares
                        or imports modules, then GCC P1689 or clang-scan-deps
  --package, --static   As above
  --resolve             Map missing includes to installed packages
  --no-scan-cache       Ignore and do not store cached scan results
  --timings             Report measured launcher stages on stderr
  --metrics             Report counters (subprocesses, hashing, lookups,
                        manifests, artifacts) on stderr
  --help, --version

Use --cxxflag=-O2 for arguments beginning with '-'. All arguments following
the script belong to the program. No shell expansion is performed.
Config: $XDG_CONFIG_HOME/cxx_execute/config.conf (or ~/.config/...)
Script config: script.cpp.cxx.conf. Cache: $XDG_CACHE_HOME/cxx_execute.
Config cache = off|exists|source|strict sets the same policy (the former
validate_external_dependencies = true is strict). Use --rebuild after external
changes unless the mode is strict.
Shebang: #!/usr/bin/env -S cxx_execute
)";
}

} // namespace cxx
