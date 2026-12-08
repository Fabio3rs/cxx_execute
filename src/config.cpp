#include "cxx_execute.hpp"
#include <charconv>
#include <fstream>
#include <sstream>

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

void config(const fs::path &path, Options &out, bool local) {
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
                cli.packages.push_back(value());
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
                    scan_option = name;
                } else if (name == "--no-scan-cache") {
                    cli.scan_cache = false;
                    scan_option = name;
                } else if (name == "--verbose") {
                    cli.verbose = true;
                } else if (name == "--timings") {
                    cli.timings = true;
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
            const bool subcommand =
                cli.action == "scan" || cli.action == "packages";
            if (subcommand) {
                cli.inputs.push_back(arg);
                continue;
            }
            // Subcommands only as the first positional argument: a script
            // named "scan" still runs as "cxx_execute -- scan".
            if (!ended && (arg == "scan" || arg == "packages")) {
                cli.action = arg;
                continue;
            }
            if (!ended && arg == "cache") {
                if (++i >= argc || (std::string(argv[i]) != "stats" &&
                                    std::string(argv[i]) != "clean")) {
                    throw Error("expected cache stats or cache clean");
                }
                cli.action = argv[i];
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
        cli.action != "packages") {
        throw Error(scan_option + " is only valid with scan or packages");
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

    Options out;
    config(xdg("XDG_CONFIG_HOME", ".config") / "cxx_execute/config.conf", out,
           false);
    if (!cli.script.empty()) {
        config(cxx::absolute(cli.script + ".cxx.conf"), out, true);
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
    out.rebuild = cli.rebuild;
    out.rebuild_pch = cli.rebuild_pch;
    out.inputs = cli.inputs;
    out.format = cli.format;
    out.backend = cli.backend;
    out.packages = cli.packages;
    out.resolve_packages = cli.resolve_packages;
    out.static_link = cli.static_link;
    out.scan_cache = cli.scan_cache;

    if (out.rebuild_pch && !out.pch) {
        throw Error("--rebuild-pch conflicts with disabled PCH");
    }
    if (out.standard.empty() || out.optimization.empty()) {
        throw Error("standard and optimization cannot be empty");
    }

    return out;
}

std::string help() {
    return R"(cxx_execute 0.1.0 — execute C++ scripts on Linux
Usage: cxx_execute [options] [--] script.cpp [program arguments...]
       cxx_execute cache stats|clean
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
  --verbose             Explain decisions on stderr

Dependency inspection (never runs the program):
  scan                  Report the dependencies of the given units
  --format text|json|dot
  --backend auto|legacy|gcc|clang
                        auto: preprocessor (-M -MG) unless the unit declares
                        or imports modules, then GCC P1689 or clang-scan-deps
  --package MODULE      Add a pkg-config module's flags (repeatable)
  --resolve             Map missing includes to installed packages
  --static              Use static-linking package metadata
  --no-scan-cache       Ignore and do not store cached scan results
  --timings             Report measured launcher stages on stderr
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
