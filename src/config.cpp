#include "config_file.hpp"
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

// Advances i past the array that starts at text[i] ('[').
Strings parse_array(std::string_view text, std::size_t &i) {
    if (i == text.size() || text[i] != '[') {
        throw Error("expected array of quoted strings");
    }

    ++i;
    Strings result;
    for (;;) {
        space(text, i);
        if (i < text.size() && text[i] == ']') {
            ++i;
            return result;
        }
        result.push_back(parse_string(text, i));
        space(text, i);
        if (i < text.size() && text[i] == ',') {
            ++i;
            continue;
        }
        if (i < text.size() && text[i] == ']') {
            ++i;
            return result;
        }
        throw Error("expected ',' or ']' in array");
    }
}

} // namespace

namespace config {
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
    auto result = parse_array(text, i);
    finish(text, i);
    return result;
}

std::size_t value_extent(std::string_view text) {
    std::size_t i = 0;
    space(text, i);
    if (i < text.size() && (text[i] == '"' || text[i] == '\'')) {
        parse_string(text, i);
    } else if (i < text.size() && text[i] == '[') {
        parse_array(text, i);
    } else {
        while (i < text.size() && text[i] != ' ' && text[i] != '\t' &&
               text[i] != '\r' && text[i] != '#') {
            ++i;
        }
    }
    return i;
}

std::string quote(std::string_view text) {
    std::string out = "\"";
    for (char c : text) {
        switch (c) {
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        case '\\':
        case '"':
            out += '\\';
            out += c;
            break;
        default:
            out += c;
        }
    }
    return out + '"';
}
} // namespace config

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

namespace config {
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

std::uint64_t parse_cache_size(std::string_view value) {
    std::uint64_t n = 0;
    auto [end, err] =
        std::from_chars(value.data(), value.data() + value.size(), n);
    if (err != std::errc{} || end != value.data() + value.size() ||
        n > 1024ULL * 1024 * 1024) {
        throw Error("invalid cache_size_mb");
    }
    return n;
}

std::string_view policy_name(FeaturePolicy policy) {
    switch (policy) {
    case FeaturePolicy::Enabled:
        return "true";
    case FeaturePolicy::Disabled:
        return "false";
    case FeaturePolicy::Automatic:
        return "auto";
    }
    return "auto";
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

std::string_view layer_name(Layer layer) {
    switch (layer) {
    case Layer::Global:
        return "global";
    case Layer::Directory:
        return "local";
    case Layer::Script:
        return "script";
    }
    return "global";
}

fs::path global_path() {
    return xdg("XDG_CONFIG_HOME", ".config") / "cxx_execute/config.conf";
}

fs::path directory_path(const fs::path &directory) {
    return cxx::absolute(directory) / ".cxx.conf";
}

fs::path script_path(const std::string &script) {
    return cxx::absolute(script + ".cxx.conf");
}
} // namespace config

namespace {
using config::array;
using config::boolean;
using config::Layer;
using config::parse_jobs;
using config::Policies;
using config::scalar;
using config::word;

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

bool artifacts_placement(std::string_view value) {
    if (value == "global") {
        return false;
    }
    if (value == "workspace") {
        return true;
    }
    throw Error("artifacts must be global or workspace");
}

} // namespace

namespace config {
void parse(std::string_view text, const fs::path &path, Layer layer,
           Options &out, Policies &policies) {
    const bool local = layer != Layer::Global;
    std::istringstream input{std::string(text)};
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
            } else if (key == "cache_dir") {
                auto directory = scalar(value);
                if (directory.empty() ||
                    directory.find('\0') != std::string::npos) {
                    throw Error("cache_dir requires a directory");
                }
                out.cache_dir =
                    cxx::absolute(path.parent_path() / directory).string();
            } else if (key == "workspace") {
                if (!local) {
                    throw Error("workspace is not allowed in the global "
                                "configuration (only allowed in script "
                                "configuration or .cxx.conf)");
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
            } else if (key == "pch") {
                out.pch = boolean(key, value);
            } else if (key == "validate_external_dependencies") {
                // Former name of cache = strict | source.
                out.cache_mode =
                    boolean(key, value) ? CacheMode::Strict : CacheMode::Source;
            } else if (key == "dependency_tracking") {
                policies.tracking = parse_feature_policy(key, word(value));
            } else if (key == "auto_link") {
                policies.auto_link = parse_feature_policy(key, word(value));
            } else if (key == "module_paths") {
                // Relative to the configuration file's directory.
                auto &target = layer == Layer::Script ? out.module_paths_script
                               : layer == Layer::Directory
                                   ? out.module_paths_directory
                                   : out.module_paths_config;
                for (const auto &directory : array(value)) {
                    if (directory.empty()) {
                        throw Error("empty module path");
                    }
                    target.push_back(
                        cxx::absolute(path.parent_path() / directory)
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
                if (layer != Layer::Script) {
                    throw Error("sources is only allowed in script "
                                "configuration (script.cpp.cxx.conf)");
                }
                for (const auto &source : array(value)) {
                    if (source.empty()) {
                        throw Error("empty source path");
                    }
                    out.sources.push_back(
                        cxx::absolute(path.parent_path() / source).string());
                }
            } else if (key == "cache") {
                out.cache_mode = parse_cache_mode(word(value));
            } else if (key == "jobs") {
                out.jobs = parse_jobs(word(value));
            } else if (key == "cache_size_mb") {
                if (local) {
                    throw Error("cache_size_mb is only allowed in global "
                                "configuration");
                }
                out.cache_limit =
                    parse_cache_size(trim(value.substr(0, value.find('#')))) *
                    1024 * 1024;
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

bool load(const fs::path &path, Layer layer, Options &out, Policies &policies) {
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        if (ec) {
            throw Error("cannot access config " + path.string());
        }
        return false;
    }
    parse(read_file(path), path, layer, out, policies);
    return true;
}

CommandLine parse_command_line(int argc, char **argv) {
    CommandLine cl;
    Options &cli = cl.cli;
    Flags &flags = cl.flags;
    auto &pch = cl.pch;
    auto &default_pch = cl.default_pch;
    Policies &cli_policies = cl.policies;
    std::string scan_option;
    bool ended = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (!ended && arg == "--") {
            ended = true;
            continue;
        }
        if (!ended && arg != "-" && arg.starts_with('-')) {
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
                cl.jobs = parse_jobs(value());
            } else if (name == "--cache") {
                cl.cache = parse_cache_mode(value());
            } else if (name == "--cache-dir") {
                auto directory = value();
                if (directory.empty()) {
                    throw Error("--cache-dir requires a directory");
                }
                cli.cache_dir = cxx::absolute(directory).string();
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
                cl.packages.push_back(module);
            } else if (name == "--source") {
                auto source = value();
                if (source.empty()) {
                    throw Error("--source requires a file");
                }
                cl.sources.push_back(cxx::absolute(source).string());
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
                cl.module_paths.push_back(
                    cxx::absolute(directory).lexically_normal().string());
            } else if (name == "--script") {
                auto script = value();
                if (script.empty()) {
                    throw Error("--script requires a file");
                }
                cl.for_script = cxx::absolute(script).string();
            } else if (name == "--ldflag") {
                flags.ld.push_back(value());
            } else if (name == "--lib") {
                flags.libs.push_back(value());
            } else if (name == "--standard") {
                cl.standard = value();
            } else if (name == "--optimization") {
                cl.optimization = value();
            } else if (name == "--cache-size-mb") {
                cl.cache_size_mb = parse_cache_size(value());
            } else if (name == "--unset-config" || name == "--clear-config") {
                auto key = value();
                if (key.empty()) {
                    throw Error(name + " requires a configuration key");
                }
                (name == "--unset-config" ? cl.unset : cl.clear).push_back(key);
            } else if (name == "--dump-config" || name == "--save-config" ||
                       name == "--edit-config") {
                // Optional layer, only as --save-config=LAYER.
                if (!cl.config_action.empty()) {
                    throw Error("--dump-config, --save-config and "
                                "--edit-config are exclusive");
                }
                cl.config_action = name.substr(2);
                cl.config_layer =
                    eq == std::string::npos ? "" : arg.substr(eq + 1);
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
                    cl.transient.push_back(name);
                } else if (name == "--rebuild") {
                    cli.rebuild = true;
                    cl.transient.push_back(name);
                } else if (name == "--rebuild-pch") {
                    cli.rebuild_pch = cli.rebuild = true;
                    cl.transient.push_back(name);
                    if (!pch.has_value()) {
                        pch = true;
                    }
                } else if (name == "--resolve") {
                    cli.resolve_packages = true;
                    scan_option = name;
                } else if (name == "--static") {
                    cli.static_link = true;
                    cl.without_key.push_back(name);
                } else if (name == "--dependency-tracking" ||
                           name == "--no-dependency-tracking") {
                    cli_policies.tracking = name.starts_with("--no-")
                                                ? FeaturePolicy::Disabled
                                                : FeaturePolicy::Enabled;
                } else if (name == "--auto-link" || name == "--no-auto-link") {
                    cli_policies.auto_link = name.starts_with("--no-")
                                                 ? FeaturePolicy::Disabled
                                                 : FeaturePolicy::Enabled;
                } else if (name == "--default-module-paths" ||
                           name == "--no-default-module-paths") {
                    cl.default_module_paths = !name.starts_with("--no-");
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
                    cl.transient.push_back(name);
                } else if (name == "--timings") {
                    cli.timings = true;
                    cl.transient.push_back(name);
                } else if (name == "--metrics") {
                    cli.metrics = true;
                    cl.transient.push_back(name);
                } else if (name == "--help" || name == "-h") {
                    cli.action = "help";
                    return cl;
                } else if (name == "--version") {
                    cli.action = "version";
                    return cl;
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
            if (!cl.config_action.empty()) {
                throw Error("--" + cl.config_action +
                            " takes no script, subcommand or program "
                            "arguments (" +
                            arg +
                            "): select a script's configuration with "
                            "--script FILE");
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

    if (cl.config_action.empty() && (!cl.unset.empty() || !cl.clear.empty())) {
        // Changes to a layer: saved there unless another operation (a
        // dump or an edit) is asked for.
        cl.config_action = "save-config";
    }
    if (!cl.config_action.empty()) {
        if (cli.action != "run" || !cli.script.empty()) {
            throw Error("--" + cl.config_action +
                        " cannot be combined with a script or subcommand: "
                        "select a script's configuration with --script FILE");
        }
        const auto &layer = cl.config_layer;
        const bool dump = cl.config_action == "dump-config";
        if (!layer.empty() && layer != "local" && layer != "global" &&
            layer != "script" && !(dump && layer == "effective")) {
            throw Error("--" + cl.config_action + " accepts " +
                        (dump ? "local, global, script or effective"
                              : "local, global or script") +
                        ", not '" + layer + "'");
        }
        if (layer == "effective" && (!cl.unset.empty() || !cl.clear.empty())) {
            throw Error("--unset-config and --clear-config change one "
                        "layer, not the effective configuration");
        }
        if (layer == "script" && cl.for_script.empty()) {
            throw Error("--" + cl.config_action +
                        "=script requires --script FILE");
        }
        cli.action = cl.config_action;
        cli.script = cl.for_script;
    }
    if (cli.script.empty() && cli.action == "run") {
        throw Error("a script is required; use --help");
    }
    if (!scan_option.empty() && cli.action != "scan" &&
        cli.action != "packages" && cli.action != "modules") {
        throw Error(scan_option +
                    " is only valid with scan, packages or modules");
    }
    const bool cache_admin = cli.action == "stats" || cli.action == "clean";
    if (cache_admin) {
        cli.script = cl.for_script;
    }
    if (!cl.for_script.empty() && cli.action != "modules" && !cache_admin &&
        cl.config_action.empty()) {
        throw Error("--script is only valid with modules, cache stats, "
                    "cache clean, --dump-config, --save-config or --edit-config");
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
        cli.script = cl.for_script;
    }
    return cl;
}

Layers layers_for(const CommandLine &cl) {
    Layers layers;
    layers.global = global_path();
    const auto &script = cl.cli.script;
    if (!script.empty()) {
        layers.directory = directory_path(cxx::absolute(script).parent_path());
        if (script != "-") {
            layers.script = script_path(script);
        }
    } else if (!cl.config_action.empty() || cl.cli.action == "modules" ||
               cl.cli.action == "packages" || cl.cli.action == "stats" ||
               cl.cli.action == "clean") {
        layers.directory = directory_path(fs::current_path());
    }
    return layers;
}

void finalize(Options &out, const Policies &policies) {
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
}

Options resolve(const CommandLine &cl, bool environment,
                Policies *policies_out) {
    const Options &cli = cl.cli;
    Options out;
    Policies policies;
    const auto layers = layers_for(cl);
    load(layers.global, Layer::Global, out, policies);
    if (!layers.directory.empty()) {
        load(layers.directory, Layer::Directory, out, policies);
    }
    if (!layers.script.empty()) {
        load(layers.script, Layer::Script, out, policies);
    }
    for (auto [setting, cli_setting] :
         {std::pair{&policies.tracking, &cl.policies.tracking},
          std::pair{&policies.modules, &cl.policies.modules},
          std::pair{&policies.auto_link, &cl.policies.auto_link}}) {
        if (cli_setting->has_value()) {
            *setting = *cli_setting;
        }
    }
    for (auto [setting, cli_setting] :
         {std::pair{&policies.compile_commands, &cl.policies.compile_commands},
          std::pair{&policies.workspace_artifacts,
                    &cl.policies.workspace_artifacts}}) {
        if (cli_setting->has_value()) {
            *setting = *cli_setting;
        }
    }

    if (environment) {
        auto cxx = env("CXX");
        if (!cxx.empty()) {
            auto parts = split_args(cxx);
            if (parts.empty() || parts[0].empty()) {
                throw Error("CXX has no executable");
            }
            out.compiler = parts[0];
            out.compiler_args.assign(parts.begin() + 1, parts.end());
        }
    }
    if (!cli.compiler.empty()) {
        out.compiler = cli.compiler;
        out.compiler_args.clear();
    }

    if (environment) {
        Flags env_flags;
        env_flags.cpp = split_args(env("CPPFLAGS"));
        env_flags.cxx = split_args(env("CXXFLAGS"));
        env_flags.ld = split_args(env("LDFLAGS"));
        env_flags.libs = split_args(env("LDLIBS"));
        if (!out.compiler_args.empty() &&
            out.compiler_args.front().starts_with('-')) {
            env_flags.ordered = out.compiler_args;
            out.compiler_args.clear();
            append(env_flags.ordered, env_flags.cpp);
            append(env_flags.ordered, env_flags.cxx);
        }
        merge(out.flags, env_flags);
    }
    merge(out.flags, cl.flags);

    if (!cli.pch_header.empty()) {
        out.pch_header = cli.pch_header;
    } else if (cl.default_pch) {
        out.pch_header.clear();
    }
    if (cl.pch) {
        out.pch = *cl.pch;
    }
    if (cl.jobs) {
        out.jobs = *cl.jobs;
    }
    if (cl.cache) {
        out.cache_mode = *cl.cache;
    }
    if (cl.standard) {
        out.standard = *cl.standard;
        out.standard_explicit = true;
    }
    if (cl.optimization) {
        out.optimization = *cl.optimization;
    }
    if (cl.cache_size_mb) {
        out.cache_limit = *cl.cache_size_mb * 1024 * 1024;
    }
    out.validate_external_dependencies = out.cache_mode == CacheMode::Strict;
    if (!cli.cache_dir.empty()) {
        out.cache_dir = cli.cache_dir;
    }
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
    append(out.packages, cl.packages);
    append(out.sources, cl.sources);
    out.resolve_packages = cli.resolve_packages;
    out.static_link = cli.static_link;
    out.scan_cache = cli.scan_cache;
    out.module_paths_cli = cl.module_paths;
    if (cl.default_module_paths) {
        out.default_module_paths = *cl.default_module_paths;
    }

    finalize(out, policies);
    if (policies_out != nullptr) {
        *policies_out = policies;
    }
    return out;
}
} // namespace config

Options options(int argc, char **argv) {
    auto cl = config::parse_command_line(argc, argv);
    if (cl.cli.action == "help" || cl.cli.action == "version" ||
        !cl.config_action.empty()) {
        // Configuration operations read the files themselves: one that
        // is broken can still be inspected or edited.
        return cl.cli;
    }
    return config::resolve(cl, true);
}

std::string help() {
    return R"(cxx_execute 0.1.0 — execute C++ scripts on Linux
Usage: cxx_execute [options] [--] script.cpp [program arguments...]
       cxx_execute [options] - [program arguments...]  (read C++ from stdin until EOF)
       cxx_execute [--cache-dir DIR] [--script FILE] cache stats|clean
       cxx_execute cache clean-workspace [DIR]
       cxx_execute scan [options] source.cpp...
       cxx_execute packages find HEADER... | resolve MODULE... | refresh
       cxx_execute --dump-config[=LAYER] | --save-config[=LAYER] |
                   --edit-config[=LAYER] [--script FILE] [options]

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
  --cache-dir DIR       Cache root (also cache_dir in configuration)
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

Configuration (never compiles, scans or runs pkg-config; no script runs):
  --dump-config[=local|global|script|effective]
                        Print a configuration the parser accepts. A layer
                        (default: script with --script, otherwise local):
                        its file, normalized, with the command line's
                        settings applied (a preview). effective: every
                        layer and the command line merged, for inspection
                        (auto policies and the environment in comments;
                        reused as a layer it would repeat inherited values)
  --save-config[=local|global|script]
                        Write the configuration options given into one
                        layer (default as above): each replaces that key
                        only; comments and other keys are kept. Run-only
                        options (--rebuild, --timings, --metrics, --verbose,
                        program arguments) and the environment are never
                        written. Concurrent saves are serialized
  --unset-config=KEY    Remove KEY from the layer: it is inherited again
                        (repeatable; implies --save-config without another
                        operation)
  --clear-config=KEY    Write the layer's list KEY empty (cppflags, cxxflags,
                        ldflags, ldlibs, packages, module_paths, sources);
                        lists accumulate, so inherited entries remain
  --edit-config[=local|global|script]
                        Open the layer in $VISUAL, otherwise $EDITOR
                        (otherwise vi); saved only if it validates
  --script FILE         The script whose configuration is meant; local is
                        FILE's directory (without --script, the working
                        directory)
  --standard STD        Language standard (default c++23)
  --optimization LEVEL  Optimization level (default 0)
  --cache-size-mb N     Cache size limit (global; default 2048)
  --[no-]default-module-paths
                        Search the conventional module directories

Config layers, each over the previous one: global
$XDG_CONFIG_HOME/cxx_execute/config.conf (or ~/.config/...), local .cxx.conf
in the script's directory (shared by its scripts; no parent directory is
searched), script.cpp.cxx.conf; then the environment, then the command line.
Default cache root: $XDG_CACHE_HOME/cxx_execute or ~/.cache/cxx_execute.
Config cache = off|exists|source|strict sets the same policy (the former
validate_external_dependencies = true is strict). Use --rebuild after external
changes unless the mode is strict.
Shebang: #!/usr/bin/env -S cxx_execute
)";
}

} // namespace cxx
