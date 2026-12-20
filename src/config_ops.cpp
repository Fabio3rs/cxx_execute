// Configuration operations: --dump-config, --save-config, --edit-config.
//
// Purely administrative: they read and write configuration files and never
// compile, scan, query pkg-config or identify a toolchain. A file is
// changed only through the launcher's own parser (config.cpp): an edit is
// published atomically, after the new text has been validated together
// with the layers below it, and the previous file stays in place on any
// failure.
#include "config_file.hpp"
#include "internal.hpp"
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <iostream>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace cxx {
namespace {
using namespace config;

// How a key's value is written; also the canonical order of a dump.
enum class Kind : std::uint8_t {
    Text,
    Path,
    List,
    Paths,
    Bool,
    Policy,
    Choice,
    Jobs,
    Integer
};
struct Key {
    std::string_view name;
    Kind kind;
};
constexpr Key keys[] = {
    {"compiler", Kind::Text},
    {"standard", Kind::Text},
    {"optimization", Kind::Text},
    {"pch", Kind::Bool},
    {"pch_header", Kind::Path},
    {"cache", Kind::Choice},
    {"cache_dir", Kind::Path},
    {"jobs", Kind::Jobs},
    {"cache_size_mb", Kind::Integer},
    {"workspace", Kind::Path},
    {"artifacts", Kind::Choice},
    {"compile_commands", Kind::Bool},
    {"dependency_tracking", Kind::Policy},
    {"modules", Kind::Policy},
    {"auto_link", Kind::Policy},
    {"default_module_paths", Kind::Bool},
    {"module_paths", Kind::Paths},
    {"packages", Kind::List},
    {"sources", Kind::Paths},
    {"cppflags", Kind::List},
    {"cxxflags", Kind::List},
    {"ldflags", Kind::List},
    {"ldlibs", Kind::List},
};
// Former name of cache (true: strict, false: source).
constexpr std::string_view legacy_cache = "validate_external_dependencies";

std::size_t rank(std::string_view key) {
    if (key == legacy_cache) {
        key = "cache";
    }
    for (std::size_t i = 0; i < std::size(keys); ++i) {
        if (keys[i].name == key) {
            return i;
        }
    }
    return std::size(keys);
}

std::string list_text(const Strings &values) {
    std::string out = "[";
    for (std::size_t i = 0; i < values.size(); ++i) {
        out += (i == 0 ? "" : ", ") + quote(values[i]);
    }
    return out + "]";
}

// The canonical text of a value as written (already validated).
std::string normalized(std::string_view key, const std::string &raw) {
    if (key == legacy_cache) {
        return quote(boolean(std::string(key), raw) ? "strict" : "source");
    }
    const auto at = rank(key);
    if (at == std::size(keys)) {
        return raw;
    }
    switch (keys[at].kind) {
    case Kind::Text:
    case Kind::Path:
        return quote(scalar(raw));
    case Kind::List:
    case Kind::Paths:
        return list_text(array(raw));
    case Kind::Bool:
        return boolean(std::string(key), raw) ? "true" : "false";
    case Kind::Policy:
        return std::string(policy_name(parse_feature_policy(key, word(raw))));
    case Kind::Choice:
        return key == "cache"
                   ? quote(cache_mode_name(parse_cache_mode(word(raw))))
                   : quote(word(raw));
    case Kind::Jobs: {
        auto n = parse_jobs(word(raw));
        return n == 0 ? "auto" : std::to_string(n);
    }
    case Kind::Integer:
        return trim(raw.substr(0, raw.find('#')));
    }
    return raw;
}

// A configuration file as lines: values are replaced in place, so spacing,
// comments (whole-line and trailing) and the order of the keys survive.
struct Document {
    struct Entry {
        std::string key;
        std::size_t line, value_begin, value_end;
    };
    std::vector<std::string> lines;
    std::vector<Entry> entries;

    // text must have been validated by the parser.
    explicit Document(const std::string &text) {
        std::size_t at = 0;
        while (at < text.size()) {
            auto end = text.find('\n', at);
            if (end == std::string::npos) {
                end = text.size();
            }
            lines.push_back(text.substr(at, end - at));
            at = end + 1;
        }
        for (std::size_t i = 0; i < lines.size(); ++i) {
            index(i);
        }
    }

    void index(std::size_t i) {
        const auto &line = lines[i];
        auto cleaned = trim(line);
        if (cleaned.empty() || cleaned[0] == '#') {
            return;
        }
        auto eq = line.find('=');
        auto begin = line.find_first_not_of(" \t\r", eq + 1);
        if (begin == std::string::npos) {
            begin = line.size();
        }
        auto end = eq + 1 + value_extent(std::string_view(line).substr(eq + 1));
        entries.push_back({trim(line.substr(0, eq)), i, begin, end});
    }

    [[nodiscard]] const Entry *find(std::string_view key) const {
        for (const auto &e : entries) {
            if (e.key == key) {
                return &e;
            }
        }
        return nullptr;
    }

    [[nodiscard]] std::string raw(const Entry &e) const {
        return lines[e.line].substr(e.value_begin, e.value_end - e.value_begin);
    }

    void set(const std::string &key, const std::string &value) {
        // cache replaces its former name where it was written.
        const Entry *entry = find(key);
        const Entry *legacy = key == "cache" ? find(legacy_cache) : nullptr;
        if (entry == nullptr && legacy != nullptr) {
            auto &line = lines[legacy->line];
            auto indent = line.substr(0, line.find_first_not_of(" \t"));
            line =
                indent + key + " = " + value + line.substr(legacy->value_end);
            legacy = nullptr;
        } else if (entry != nullptr) {
            auto &line = lines[entry->line];
            line = line.substr(0, entry->value_begin) + value +
                   line.substr(entry->value_end);
        } else {
            lines.push_back(key + " = " + value);
        }
        if (legacy != nullptr) {
            // Both were written: the former name would still apply.
            lines.erase(lines.begin() +
                        static_cast<std::ptrdiff_t>(legacy->line));
        }
        entries.clear();
        for (std::size_t i = 0; i < lines.size(); ++i) {
            index(i);
        }
    }

    // Removes key (cache: its former name too); true if it was written.
    bool erase(const std::string &key) {
        std::vector<std::size_t> doomed;
        for (const auto &e : entries) {
            if (e.key == key || (key == "cache" && e.key == legacy_cache)) {
                doomed.push_back(e.line);
            }
        }
        std::ranges::sort(doomed, std::greater{});
        for (auto line : doomed) {
            lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(line));
        }
        entries.clear();
        for (std::size_t i = 0; i < lines.size(); ++i) {
            index(i);
        }
        return !doomed.empty();
    }

    [[nodiscard]] std::string text() const {
        std::string out;
        for (const auto &line : lines) {
            out += line + '\n';
        }
        return out;
    }
};

// A path as written in a layer: relative to the file's directory when it
// lies beneath it (the configuration moves with the project), otherwise
// absolute; always absolute in the global configuration.
std::string path_text(const std::string &absolute, const fs::path &directory,
                      Layer layer) {
    if (layer == Layer::Global) {
        return absolute;
    }
    auto relative = fs::path(absolute).lexically_relative(directory);
    if (relative.empty() || *relative.begin() == "..") {
        return absolute;
    }
    return relative.string();
}

struct Change {
    std::string key, value;
};

// The settings the command line requests, as a layer at directory writes
// them: only those given explicitly, never the values inherited from other
// layers, the environment or the defaults.
std::vector<Change> requested(const CommandLine &cl, Layer layer,
                              const fs::path &directory) {
    const auto &cli = cl.cli;
    std::vector<Change> out;
    auto paths = [&](const Strings &values) {
        Strings written;
        for (const auto &v : values) {
            written.push_back(path_text(v, directory, layer));
        }
        return list_text(written);
    };
    if (!cli.compiler.empty()) {
        out.push_back({"compiler", quote(cli.compiler)});
    }
    if (cl.standard) {
        out.push_back({"standard", quote(*cl.standard)});
    }
    if (cl.optimization) {
        out.push_back({"optimization", quote(*cl.optimization)});
    }
    // pch = true comes from --pch or --pch-default; the one --rebuild-pch
    // implies applies to that run only.
    if (cl.pch && (!*cl.pch || !cli.pch_header.empty() || cl.default_pch)) {
        out.push_back({"pch", *cl.pch ? "true" : "false"});
    }
    if (!cli.pch_header.empty()) {
        out.push_back(
            {"pch_header", quote(path_text(cli.pch_header, directory, layer))});
    } else if (cl.default_pch) {
        // The built-in header by choice: it stays chosen whatever header
        // the layers below name now or later.
        out.push_back({"pch_header", quote("")});
    }
    if (cl.cache) {
        out.push_back({"cache", quote(cache_mode_name(*cl.cache))});
    }
    if (!cli.cache_dir.empty()) {
        out.push_back(
            {"cache_dir", quote(path_text(cli.cache_dir, directory, layer))});
    }
    if (cl.jobs) {
        out.push_back(
            {"jobs", *cl.jobs == 0 ? "auto" : std::to_string(*cl.jobs)});
    }
    if (cl.cache_size_mb) {
        out.push_back({"cache_size_mb", std::to_string(*cl.cache_size_mb)});
    }
    if (!cli.workspace.empty()) {
        out.push_back(
            {"workspace", quote(path_text(cli.workspace, directory, layer))});
    }
    const auto &p = cl.policies;
    if (p.workspace_artifacts) {
        out.push_back({"artifacts",
                       quote(*p.workspace_artifacts ? "workspace" : "global")});
    }
    if (p.compile_commands) {
        out.push_back(
            {"compile_commands", *p.compile_commands ? "true" : "false"});
    }
    for (auto [key, policy] : {std::pair{"dependency_tracking", p.tracking},
                               std::pair{"modules", p.modules},
                               std::pair{"auto_link", p.auto_link}}) {
        if (policy) {
            out.push_back({key, std::string(policy_name(*policy))});
        }
    }
    if (cl.default_module_paths) {
        out.push_back({"default_module_paths",
                       *cl.default_module_paths ? "true" : "false"});
    }
    if (!cl.module_paths.empty()) {
        out.push_back({"module_paths", paths(cl.module_paths)});
    }
    if (!cl.packages.empty()) {
        out.push_back({"packages", list_text(cl.packages)});
    }
    if (!cl.sources.empty()) {
        out.push_back({"sources", paths(cl.sources)});
    }
    for (auto [key, values] : {std::pair{"cppflags", &cl.flags.cpp},
                               std::pair{"cxxflags", &cl.flags.cxx},
                               std::pair{"ldflags", &cl.flags.ld},
                               std::pair{"ldlibs", &cl.flags.libs}}) {
        if (!values->empty()) {
            out.push_back({key, list_text(*values)});
        }
    }
    return out;
}

void note(const std::string &message) {
    std::cerr << "cxx_execute: " << message << '\n';
}

// What no layer can record faithfully: refused before anything is written.
void require_representable(const CommandLine &cl, Layer layer) {
    for (const auto &option : cl.without_key) {
        throw Error(option +
                    " has no configuration key: pass it when running the "
                    "script");
    }
    // A file applies all its cppflags before its cxxflags.
    const auto &f = cl.flags;
    Strings split = f.cpp;
    append(split, f.cxx);
    if (split != f.ordered) {
        throw Error(
            "--cppflag and --cxxflag are interleaved, but a configuration "
            "file applies all cppflags before cxxflags: this order cannot "
            "be recorded. Give each list in that order, or the flags whose "
            "order matters with one option (both reach the compiler)");
    }
    if (layer == Layer::Global && !cl.cli.workspace.empty()) {
        throw Error("--workspace cannot be saved in the global configuration: "
                    "use a script's configuration or .cxx.conf");
    }
    if (layer != Layer::Script && !cl.sources.empty()) {
        throw Error("--source can only be saved in a script's configuration "
                    "(--script FILE)");
    }
    if (layer != Layer::Global && cl.cache_size_mb) {
        throw Error("--cache-size-mb can only be saved in the global "
                    "configuration (--save-config=global)");
    }
    const auto set = requested(cl, layer, {});
    auto requested_key = [&](std::string_view key) {
        return std::ranges::any_of(
            set, [&](const Change &c) { return c.key == key; });
    };
    std::set<std::string> seen;
    for (const auto *list : {&cl.unset, &cl.clear}) {
        const bool clearing = list == &cl.clear;
        const std::string option =
            clearing ? "--clear-config" : "--unset-config";
        for (auto key : *list) {
            if (key == legacy_cache) {
                key = "cache";
            }
            if (rank(key) == std::size(keys)) {
                throw Error(option + ": unknown configuration key: " + key);
            }
            const auto kind = keys[rank(key)].kind;
            if (clearing && kind != Kind::List && kind != Kind::Paths) {
                throw Error("--clear-config applies to lists (cppflags, "
                            "cxxflags, ldflags, ldlibs, packages, "
                            "module_paths, sources); " +
                            key + " is not one: use --unset-config=" + key);
            }
            if (requested_key(key) || !seen.insert(key).second) {
                throw Error(key + " is both " +
                            (clearing ? "cleared" : "unset") +
                            " and set by this command line");
            }
        }
    }
}

// Whether the command line changes the selected layer.
bool changes_layer(const CommandLine &cl, Layer layer) {
    return !requested(cl, layer, {}).empty() || !cl.without_key.empty() ||
           !cl.unset.empty() || !cl.clear.empty();
}

struct Target {
    Layer layer;
    fs::path path;
};

Target target_of(const CommandLine &cl, const Layers &layers) {
    auto layer = cl.config_layer;
    if (layer.empty()) {
        layer = cl.for_script.empty() ? "local" : "script";
    }
    if (layer == "global") {
        return {Layer::Global, layers.global};
    }
    if (layer == "script") {
        return {Layer::Script, layers.script};
    }
    return {Layer::Directory, layers.directory};
}

// The layers below target, then target's text, through the parser and the
// policy checks: what runs of the scripts would see, without the
// environment and the command line.
void validate(const std::string &text, const Target &target,
              const Layers &layers) {
    Options o;
    Policies p;
    if (target.layer != Layer::Global) {
        load(layers.global, Layer::Global, o, p);
    }
    if (target.layer == Layer::Script) {
        load(layers.directory, Layer::Directory, o, p);
    }
    parse(text, target.path, target.layer, o, p);
    o.action = "config";
    finalize(o, p);
}

std::optional<std::string> read_existing(const fs::path &path) {
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        if (ec) {
            throw Error("cannot access config " + path.string());
        }
        return std::nullopt;
    }
    return read_file(path);
}

// The current text with the command line's settings applied.
std::string apply(const CommandLine &cl, const Target &target,
                  const std::string &current) {
    require_representable(cl, target.layer);
    Document doc(current);
    for (const auto &change :
         requested(cl, target.layer, target.path.parent_path())) {
        doc.set(change.key, change.value);
    }
    for (auto key : cl.unset) {
        doc.erase(key == legacy_cache ? std::string("cache") : key);
    }
    for (const auto &key : cl.clear) {
        // Lists accumulate across layers: an empty one adds nothing and
        // removes nothing inherited.
        doc.set(key, "[]");
    }
    return doc.text();
}

void write_all(int fd, std::string_view contents, const std::string &name) {
    while (!contents.empty()) {
        auto n = ::write(fd, contents.data(), contents.size());
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            throw Error("cannot write " + name);
        }
        contents.remove_prefix(static_cast<std::size_t>(n));
    }
}

// Publishes contents at path atomically: a temporary file beside it,
// checked, synced and renamed over it. A symlink is followed (its target
// is replaced, not the link); the file keeps its permissions.
void publish(const fs::path &path, const std::string &contents) {
    fs::path target = path;
    if (fs::is_symlink(path)) {
        std::error_code ec;
        target = fs::canonical(path, ec);
        if (ec) {
            throw Error("dangling symlink: " + path.string());
        }
    }
    auto directory = target.parent_path();
    std::optional<mode_t> mode;
    if (struct stat st{}; ::stat(target.c_str(), &st) == 0) {
        mode = st.st_mode & 07777;
    }
    std::string temporary =
        (directory / ("." + target.filename().string() + ".tmp-XXXXXX"))
            .string();
    Fd fd(::mkostemp(temporary.data(), O_CLOEXEC));
    if (fd.value < 0) {
        throw Error("cannot create a temporary file in " + directory.string());
    }
    try {
        write_all(fd.value, contents, temporary);
        if ((mode && ::fchmod(fd.value, *mode) != 0) ||
            ::fsync(fd.value) != 0) {
            throw Error("cannot write " + temporary);
        }
        if (read_file(temporary) != contents) {
            throw Error("the temporary copy differs from what was written: " +
                        temporary);
        }
        if (::rename(temporary.c_str(), target.c_str()) != 0) {
            throw Error("cannot replace " + target.string());
        }
    } catch (...) {
        ::unlink(temporary.c_str());
        throw;
    }
    Fd dir(::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (dir.value >= 0) {
        ::fsync(dir.value);
    }
}

void prepare_directory(const Target &target, const CommandLine &cl) {
    if (!cl.for_script.empty() && !fs::exists(cl.for_script)) {
        throw Error("script not found: " + cl.for_script +
                    " (its configuration is named after it)");
    }
    if (target.layer == Layer::Global) {
        fs::create_directories(target.path.parent_path());
    }
}

std::string describe(const Target &target) {
    switch (target.layer) {
    case Layer::Global:
        return "global configuration";
    case Layer::Directory:
        return "local configuration";
    case Layer::Script:
        return "script configuration";
    }
    return "configuration";
}

// Lock the directory containing the resolved target. Its inode stays
// stable across atomic replacement and is independent of XDG_CACHE_HOME.
std::vector<Lock> config_locks(const Target &target, const Layers &layers) {
    std::vector<fs::path> directories{
        fs::weakly_canonical(target.path).parent_path()};
    auto add = [&](const fs::path &file) {
        auto directory = fs::weakly_canonical(file).parent_path();
        if (fs::is_directory(directory)) {
            directories.push_back(std::move(directory));
        }
    };
    if (target.layer != Layer::Global) {
        add(layers.global);
    }
    if (target.layer == Layer::Script) {
        add(layers.directory);
    }
    std::ranges::sort(directories);
    auto duplicates = std::ranges::unique(directories);
    directories.erase(duplicates.begin(), duplicates.end());
    std::vector<Lock> locks;
    for (const auto &directory : directories) {
        locks.push_back(Lock::directory(directory, true));
    }
    return locks;
}

void report_transient(const CommandLine &cl) {
    for (const auto &option : cl.transient) {
        note("note: " + option + " applies to one run; not recorded");
    }
}

int save(const CommandLine &cl, const Layers &layers) {
    const auto target = target_of(cl, layers);
    report_transient(cl);
    const auto changes = requested(cl, target.layer, {});
    if (!changes_layer(cl, target.layer)) {
        throw Error("--save-config: no setting given (for example "
                    "--cxxflag=-Wall, --modules=off, --pch-default or "
                    "--unset-config=KEY)");
    }
    require_representable(cl, target.layer);
    prepare_directory(target, cl);
    // Read, change and publish under the file's lock: concurrent saves
    // apply one after the other, none lost.
    auto locks = config_locks(target, layers);
    auto current = read_existing(target.path);
    if (current) {
        try {
            validate(*current, target, layers);
        } catch (const Error &e) {
            throw Error(std::string(e.what()) +
                        " (nothing saved: correct it with --edit-config)");
        }
    }
    auto text = apply(cl, target, current.value_or(""));
    validate(text, target, layers);
    if (current ? text == *current : trim(text).empty()) {
        std::cout << "unchanged " << target.path.string() << '\n';
        return 0;
    }
    if (current && text.empty() && !fs::is_symlink(target.path)) {
        // Nothing left, not even a comment: the layer is gone.
        if (::unlink(target.path.c_str()) != 0) {
            throw Error("cannot remove " + target.path.string());
        }
        std::cout << "removed " << target.path.string() << '\n';
        return 0;
    }
    publish(target.path, text);
    std::string names;
    for (const auto &c : changes) {
        names += (names.empty() ? "" : ", ") + c.key;
    }
    for (const auto &key : cl.unset) {
        names += (names.empty() ? "" : ", ") + key + " (unset)";
    }
    for (const auto &key : cl.clear) {
        names += (names.empty() ? "" : ", ") + key + " (cleared)";
    }
    std::cout << (current ? "updated " : "created ") << target.path.string()
              << ": " << names << '\n';
    return 0;
}

// A layer's settings in canonical form (with the command line's applied):
// valid where the file is, as its relative paths are kept.
int dump_layer(const CommandLine &cl, const Layers &layers) {
    const auto target = target_of(cl, layers);
    report_transient(cl);
    auto current = read_existing(target.path);
    if (current) {
        validate(*current, target, layers);
    }
    const bool preview = changes_layer(cl, target.layer);
    auto text = current.value_or("");
    if (preview) {
        text = apply(cl, target, text);
        validate(text, target, layers);
    }
    std::cout << "# cxx_execute: " << describe(target) << ", "
              << target.path.string() << (current ? "" : " (not present)")
              << '\n';
    if (preview) {
        std::cout << "# with the settings of this command line (not saved)\n";
    }
    Document doc(text);
    auto entries = doc.entries;
    std::ranges::stable_sort(entries, {},
                             [](const auto &e) { return rank(e.key); });
    for (const auto &e : entries) {
        auto key = e.key == legacy_cache ? std::string("cache") : e.key;
        std::cout << key << " = " << normalized(e.key, doc.raw(e)) << '\n';
    }
    return 0;
}

// Every layer, then the command line: the settings runs would use, written
// as one configuration (valid as a script's). The environment is applied
// at run time and is shown in comments only, never as values.
int dump_effective(const CommandLine &cl, const Layers &layers) {
    report_transient(cl);
    Policies policies;
    auto o = resolve(cl, false, &policies);
    std::vector<std::string> warnings;

    auto status = [](const fs::path &p) {
        return p.string() + (fs::exists(p) ? "" : " (not present)");
    };
    std::cout << "# cxx_execute: effective configuration\n"
              << "# Layers, each over the previous one:\n"
              << "#   global  " << status(layers.global) << '\n';
    if (!layers.directory.empty()) {
        std::cout << "#   local   " << status(layers.directory) << '\n';
    }
    if (!layers.script.empty()) {
        std::cout << "#   script  " << status(layers.script) << '\n';
    }
    if (changes_layer(cl, Layer::Script)) {
        std::cout << "#   command line\n";
    }
    for (const auto &option : cl.without_key) {
        warnings.push_back(option + " has no configuration key: not shown");
    }
    std::cout << "# For inspection: every layer merged (paths absolute). The "
                 "parser accepts it,\n# but reused as a layer it would repeat "
                 "what that layer inherits (lists\n# accumulate): change one "
                 "layer with --save-config or --edit-config instead.\n";

    // The environment: read at run time, after the files and before the
    // command line.
    Strings environment;
    for (const auto *name : {"CXX", "CPPFLAGS", "CXXFLAGS", "LDFLAGS", "LDLIBS",
                             "CXX_MODULE_PATH"}) {
        auto value = env(name);
        if (!value.empty()) {
            environment.push_back(std::string(name) + " = " + quote(value));
        }
    }
    if (!environment.empty()) {
        std::cout << "# Environment (applied after the files, before the "
                     "command line; not recorded here):\n";
        for (const auto &line : environment) {
            std::cout << "#   " << line << '\n';
        }
    }
    auto has_env = [](std::initializer_list<const char *> names) {
        return std::ranges::any_of(
            names, [](const char *n) { return !env(n).empty(); });
    };
    auto cxx = split_args(env("CXX"));
    const bool env_compile_flags = has_env({"CPPFLAGS", "CXXFLAGS"}) ||
                                   (cxx.size() > 1 && cxx[1].starts_with('-'));
    if (env_compile_flags && !cl.flags.ordered.empty()) {
        warnings.emplace_back(
            "the command line's compile flags follow CPPFLAGS/CXXFLAGS when "
            "running, but would precede them as configuration");
    }
    if (has_env({"LDFLAGS"}) && !cl.flags.ld.empty()) {
        warnings.emplace_back("the command line's --ldflag follow LDFLAGS when "
                              "running, but would precede them as "
                              "configuration");
    }
    if (has_env({"LDLIBS"}) && !cl.flags.libs.empty()) {
        warnings.emplace_back("the command line's --lib follow LDLIBS when "
                              "running, but would precede them as "
                              "configuration");
    }
    if (has_env({"CXX_MODULE_PATH"}) && !cl.module_paths.empty()) {
        warnings.emplace_back(
            "--module-path directories precede CXX_MODULE_PATH when running, "
            "but would follow them as configuration");
    }
    for (const auto &w : warnings) {
        note("warning: " + w);
        std::cout << "# warning: " << w << '\n';
    }

    std::cout << '\n';
    const bool env_compiler = !env("CXX").empty() && cl.cli.compiler.empty();
    if (!o.compiler.empty()) {
        std::cout << "compiler = " << quote(o.compiler)
                  << (env_compiler ? "  # CXX overrides it when running" : "")
                  << '\n';
    } else {
        std::cout << (env_compiler ? "# compiler: not set (CXX selects it "
                                     "when running)\n"
                                   : "# compiler: not set (the first of c++, "
                                     "g++ and clang++ in PATH)\n");
    }
    std::cout << "standard = " << quote(o.standard) << '\n'
              << "optimization = " << quote(o.optimization) << '\n'
              << "pch = " << (o.pch ? "true" : "false") << '\n'
              << "pch_header = " << quote(o.pch_header)
              << (o.pch && o.pch_header.empty()
                      ? "  # the built-in prefix header"
                      : "")
              << '\n'
              << "cache = " << quote(cache_mode_name(o.cache_mode)) << '\n'
              << "jobs = " << (o.jobs == 0 ? "auto" : std::to_string(o.jobs))
              << '\n'
              << "# cache_size_mb = " << o.cache_limit / (1024 * 1024)
              << "  (global configuration only)\n";
    if (!o.cache_dir.empty()) {
        std::cout << "cache_dir = " << quote(o.cache_dir) << '\n';
    }
    if (!o.workspace.empty()) {
        std::cout << "workspace = " << quote(o.workspace) << '\n';
    } else {
        std::cout << "# workspace: the script's directory\n";
    }
    std::cout << "artifacts = "
              << quote(o.workspace_artifacts ? "workspace" : "global") << '\n'
              << "compile_commands = "
              << (o.compile_commands ? "true" : "false") << '\n';

    // Policies as set (auto included); what is decided per build is said.
    const auto tracking = policies.tracking.value_or(FeaturePolicy::Automatic);
    std::string tracking_note;
    if (tracking == FeaturePolicy::Automatic) {
        tracking_note = o.dependency_tracking
                            ? "  # on: modules or auto_link = true needs it"
                        : o.modules_policy == FeaturePolicy::Disabled &&
                                o.auto_link_policy == FeaturePolicy::Disabled
                            ? "  # off: neither modules nor auto_link needs it"
                            : "  # per build: when modules or auto_link (auto) "
                              "need a scan";
    }
    std::cout << "dependency_tracking = " << policy_name(tracking)
              << tracking_note << '\n';
    for (auto [name, set, value, decided] :
         {std::tuple{"modules", policies.modules, o.modules_policy,
                     "when a unit declares or imports modules"},
          std::tuple{"auto_link", policies.auto_link, o.auto_link_policy,
                     "after a build misses a header or symbols, or for an "
                     "imported module's package"}}) {
        std::cout << name << " = " << policy_name(value);
        if (value == FeaturePolicy::Automatic) {
            std::cout << "  # per build: " << decided;
        } else if (set.value_or(FeaturePolicy::Automatic) != value) {
            std::cout << "  # auto: off without dependency tracking";
        }
        std::cout << '\n';
    }

    Strings module_paths = o.module_paths_cli;
    append(module_paths, o.module_paths_script);
    append(module_paths, o.module_paths_directory);
    append(module_paths, o.module_paths_config);
    std::cout << "default_module_paths = "
              << (o.default_module_paths ? "true" : "false") << '\n'
              << "module_paths = " << list_text(module_paths) << '\n'
              << "packages = " << list_text(o.packages) << '\n';
    if (!o.sources.empty()) {
        std::cout << "sources = " << list_text(o.sources) << '\n';
    } else {
        std::cout << "# sources: none (the script is the only unit)\n";
    }
    // Only the combined order reaches the compiler: when the layers
    // interleave the two lists it is kept whole, in cxxflags.
    Strings split = o.flags.cpp;
    append(split, o.flags.cxx);
    if (split == o.flags.ordered) {
        std::cout << "cppflags = " << list_text(o.flags.cpp) << '\n'
                  << "cxxflags = " << list_text(o.flags.cxx) << '\n';
    } else {
        std::cout << "# cppflags and cxxflags interleave across the layers: "
                     "their compile order\n# is kept whole, in cxxflags\n"
                  << "cppflags = []\n"
                  << "cxxflags = " << list_text(o.flags.ordered) << '\n';
    }
    std::cout << "ldflags = " << list_text(o.flags.ld) << '\n'
              << "ldlibs = " << list_text(o.flags.libs) << '\n';
    return 0;
}

// --- --edit-config ----------------------------------------------------

// $VISUAL, otherwise $EDITOR, otherwise vi: words split without a shell,
// the file appended. The editor owns the terminal meanwhile: SIGINT and
// SIGQUIT are its own; SIGTERM or SIGHUP still end the operation.
int run_editor(const fs::path &file) {
    auto command = env("VISUAL");
    if (trim(command).empty()) {
        command = env("EDITOR");
    }
    if (trim(command).empty()) {
        command = "vi";
    }
    auto args = split_args(command);
    if (args.empty() || args[0].empty()) {
        throw Error("VISUAL/EDITOR names no program");
    }
    args.push_back(file.string());
    std::vector<char *> argv;
    for (auto &a : args) {
        argv.push_back(a.data());
    }
    argv.push_back(nullptr);

    struct sigaction ignore{}, old_int{}, old_quit{};
    ignore.sa_handler = SIG_IGN;
    ::sigemptyset(&ignore.sa_mask);
    ::sigaction(SIGINT, &ignore, &old_int);
    ::sigaction(SIGQUIT, &ignore, &old_quit);
    struct Restore {
        struct sigaction *i, *q;
        ~Restore() {
            ::sigaction(SIGINT, i, nullptr);
            ::sigaction(SIGQUIT, q, nullptr);
        }
    } restore{&old_int, &old_quit};

    posix_spawnattr_t attr;
    ::posix_spawnattr_init(&attr);
    sigset_t defaults, mask;
    ::sigemptyset(&defaults);
    for (int s : {SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGPIPE}) {
        ::sigaddset(&defaults, s);
    }
    ::sigemptyset(&mask);
    ::posix_spawnattr_setsigdefault(&attr, &defaults);
    ::posix_spawnattr_setsigmask(&attr, &mask);
    ::posix_spawnattr_setflags(&attr,
                               POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
    pid_t pid = -1;
    int rc =
        ::posix_spawnp(&pid, argv[0], nullptr, &attr, argv.data(), environ);
    ::posix_spawnattr_destroy(&attr);
    if (rc != 0) {
        throw Error("cannot run the editor " + args[0] + " (VISUAL/EDITOR)",
                    127);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            throw Error("cannot wait for the editor");
        }
    }
    check_interrupted();
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}

std::string template_for(const Target &target, const CommandLine &cl) {
    std::string scope =
        target.layer == Layer::Global ? "every script"
        : target.layer == Layer::Directory
            ? "the scripts in " + target.path.parent_path().string()
            : fs::path(cl.for_script).filename().string();
    return "# cxx_execute: " + describe(target) + " (" + scope +
           ").\n# One key = value per line; see cxx_execute --help. "
           "For example:\n# cxxflags = [\"-Wall\"]\n";
}

bool ask_again() {
    if (::isatty(STDIN_FILENO) == 0 || ::isatty(STDERR_FILENO) == 0) {
        return false;
    }
    std::cerr << "Edit again? [Y/n] " << std::flush;
    std::string answer;
    if (!std::getline(std::cin, answer)) {
        return false;
    }
    answer = trim(answer);
    return answer.empty() || answer == "y" || answer == "Y" || answer == "yes";
}

int edit(const CommandLine &cl, const Layers &layers) {
    const auto target = target_of(cl, layers);
    report_transient(cl);
    prepare_directory(target, cl);
    const auto original_target = fs::weakly_canonical(target.path);
    const auto original = read_existing(target.path);
    std::string seed = original.value_or("");
    const bool settings = changes_layer(cl, target.layer);
    if (settings) {
        if (original) {
            validate(*original, target, layers);
        }
        seed = apply(cl, target, seed);
    } else if (!original) {
        seed = template_for(target, cl);
    }

    // The copy being edited lives in the temporary directory until it is
    // valid; the file itself is replaced only then.
    std::string copy =
        (fs::temp_directory_path() /
         ("cxx_execute-" + target.path.filename().string() + "-XXXXXX.conf"))
            .string();
    {
        Fd fd(::mkostemps(copy.data(), 5, O_CLOEXEC));
        if (fd.value < 0) {
            throw Error("cannot create a temporary file for editing");
        }
        try {
            write_all(fd.value, seed, copy);
        } catch (...) {
            ::unlink(copy.c_str());
            throw;
        }
    }
    for (;;) {
        int code = 0;
        try {
            code = run_editor(copy);
        } catch (...) {
            ::unlink(copy.c_str());
            throw;
        }
        if (code != 0) {
            ::unlink(copy.c_str());
            throw Error("the editor exited with status " +
                        std::to_string(code) + "; nothing saved");
        }
        auto edited = read_file(copy);
        const bool unchanged =
            original ? edited == *original
                     : trim(edited).empty() || (!settings && edited == seed);
        if (unchanged) {
            ::unlink(copy.c_str());
            std::cout << "unchanged " << target.path.string() << '\n';
            return 0;
        }
        try {
            validate(edited, target, layers);
        } catch (const Error &e) {
            note(e.what());
            if (ask_again()) {
                continue;
            }
            throw Error("nothing saved; the edited copy is kept at " + copy);
        }
        // The comparison and the publication under the lock: a save that
        // ran meanwhile is never overwritten.
        auto locks = config_locks(target, layers);
        if (fs::weakly_canonical(target.path) != original_target ||
            read_existing(target.path) != original) {
            throw Error(target.path.string() +
                        " changed while it was being edited; nothing saved "
                        "(the edited copy is kept at " +
                        copy + ")");
        }
        try {
            validate(edited, target, layers);
        } catch (const Error &e) {
            throw Error(std::string(e.what()) +
                        " (nothing saved; the edited copy is kept at " + copy +
                        ")");
        }
        publish(target.path, edited);
        ::unlink(copy.c_str());
        std::cout << (original ? "updated " : "created ")
                  << target.path.string() << '\n';
        return 0;
    }
}

} // namespace

int config_command(int argc, char **argv) {
    auto cl = parse_command_line(argc, argv);
    const auto layers = layers_for(cl);
    if (cl.config_action == "save-config") {
        return save(cl, layers);
    }
    if (cl.config_action == "edit-config") {
        return edit(cl, layers);
    }
    if (cl.config_layer == "effective") {
        return dump_effective(cl, layers);
    }
    return dump_layer(cl, layers);
}

} // namespace cxx
