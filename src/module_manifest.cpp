// Module manifests (the libc++.modules.json format) and the module search
// path.
#include "internal.hpp"
#include "json.hpp"
#include "modules.hpp"
#include <algorithm>
#include <set>

namespace cxx {
namespace {
const json::Value *member(const json::Value &object, std::string_view key) {
    return object.is_object() ? object.find(key) : nullptr;
}

bool boolean(const json::Value *value, bool fallback) {
    if (value == nullptr) {
        return fallback;
    }
    if (const auto *b = std::get_if<bool>(&value->data)) {
        return *b;
    }
    throw Error("expected true or false");
}

Strings strings(const json::Value *value) {
    Strings out;
    if (value == nullptr) {
        return out;
    }
    if (!value->is_array()) {
        throw Error("expected an array of strings");
    }
    for (const auto &item : value->array()) {
        if (!item.is_string()) {
            throw Error("expected an array of strings");
        }
        out.push_back(item.string());
    }
    return out;
}

// A path of the manifest, relative to its directory unless absolute.
fs::path manifest_path(const fs::path &base, const std::string &path) {
    if (path.empty()) {
        throw Error("empty path");
    }
    return (fs::path(path).is_absolute() ? fs::path(path) : base / path)
        .lexically_normal();
}

// A macro name as -D accepts it: an identifier.
bool identifier(std::string_view name) {
    if (name.empty() ||
        (std::isdigit(static_cast<unsigned char>(name[0])) != 0)) {
        return false;
    }
    return std::ranges::all_of(name, [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
    });
}

Strings split_list(std::string_view text) {
    Strings out;
    std::size_t begin = 0;
    while (begin <= text.size()) {
        auto end = text.find(':', begin);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        out.emplace_back(text.substr(begin, end - begin));
        begin = end + 1;
    }
    return out;
}
} // namespace

bool module_manifest_name(std::string_view filename) {
    constexpr std::string_view suffix = ".modules.json";
    return filename.size() > suffix.size() && filename.ends_with(suffix);
}

ModuleManifest read_module_manifest(const fs::path &path,
                                    const ManifestPathResolver &resolve) {
    ModuleManifest out;
    out.path = cxx::absolute(path).lexically_normal();
    const auto base = out.path.parent_path();
    auto resolve_path = [&](const std::string &value, bool source) {
        return resolve ? resolve(base, value, source)
                       : manifest_path(base, value);
    };
    auto document = json::parse(read_file(out.path));
    const auto *modules = member(document, "modules");
    if (modules == nullptr || !modules->is_array()) {
        throw Error(out.path.string() + ": not a module manifest (no "
                                        "\"modules\" array)");
    }
    if (const auto *version = member(document, "version"); version != nullptr) {
        const auto *number = std::get_if<double>(&version->data);
        if (number == nullptr || *number != 1) {
            throw Error(out.path.string() +
                        ": unsupported module manifest version");
        }
    }
    for (const auto &m : modules->array()) {
        ModuleManifestEntry entry;
        try {
            const auto *name = member(m, "logical-name");
            const auto *source = member(m, "source-path");
            if (name == nullptr || source == nullptr || !name->is_string() ||
                !source->is_string() || name->string().empty()) {
                throw Error("an entry without logical-name or source-path");
            }
            entry.logical_name = name->string();
            entry.source = resolve_path(source->string(), true);
            entry.interface = boolean(member(m, "is-interface"), true);
            entry.std_library = boolean(member(m, "is-std-library"), false);
            if (const auto *local = member(m, "local-arguments")) {
                for (const auto &d :
                     strings(member(*local, "include-directories"))) {
                    entry.flags.push_back("-I" +
                                          resolve_path(d, false).string());
                }
                for (const auto &d :
                     strings(member(*local, "system-include-directories"))) {
                    append(entry.flags,
                           {"-isystem", resolve_path(d, false).string()});
                }
                if (const auto *definitions = member(*local, "definitions")) {
                    if (!definitions->is_array()) {
                        throw Error("definitions must be an array");
                    }
                    for (const auto &d : definitions->array()) {
                        const auto *n = member(d, "name");
                        const auto *v = member(d, "value");
                        if (n == nullptr || !n->is_string() ||
                            !identifier(n->string()) ||
                            (v != nullptr && !v->is_string())) {
                            throw Error("a definition must have an "
                                        "identifier name and a string value");
                        }
                        entry.flags.push_back(
                            "-D" + n->string() +
                            (v != nullptr ? "=" + v->string() : ""));
                    }
                }
            }
            // Vendor extensions: "_<vendor>": {"pkg-config": ..., "imports"}.
            for (const auto &[key, value] : m.object()) {
                if (!key.starts_with('_') || !value.is_object()) {
                    continue;
                }
                if (const auto *pkg = member(value, "pkg-config");
                    pkg != nullptr && pkg->is_string() &&
                    !pkg->string().empty()) {
                    if (pkg->string().starts_with('-')) {
                        throw Error("invalid pkg-config package " +
                                    pkg->string());
                    }
                    if (std::ranges::find(entry.packages, pkg->string()) ==
                        entry.packages.end()) {
                        entry.packages.push_back(pkg->string());
                    }
                }
                for (const auto &i : strings(member(value, "imports"))) {
                    entry.imports.push_back(i);
                }
            }
        } catch (const Error &e) {
            out.problems.push_back(e.what());
            continue;
        }
        out.modules.push_back(std::move(entry));
    }
    return out;
}

const Strings &module_interface_extensions() {
    static const Strings extensions{".cppm", ".ccm", ".cxxm",
                                    ".c++m", ".ixx", ".mpp"};
    return extensions;
}

std::string_view origin_name(ProviderOrigin origin) {
    switch (origin) {
    case ProviderOrigin::Unit:
        return "unit";
    case ProviderOrigin::Local:
        return "local";
    case ProviderOrigin::ModulePath:
        return "module-path";
    case ProviderOrigin::Package:
        return "pkg-config";
    case ProviderOrigin::Toolchain:
        return "toolchain";
    case ProviderOrigin::Prebuilt:
        return "prebuilt";
    }
    return "?";
}

std::vector<ModulePathEntry> module_search_path(const Options &o) {
    std::vector<ModulePathEntry> out;
    std::set<std::string> seen;
    auto add = [&](const fs::path &directory, std::string_view origin) {
        if (directory.empty()) {
            return;
        }
        ModulePathEntry entry;
        entry.directory = cxx::absolute(directory).lexically_normal();
        entry.origin = origin;
        std::error_code ec;
        entry.exists = fs::is_directory(entry.directory, ec);
        // Symlinks resolved: one directory reached twice keeps its first
        // place (and origin).
        auto canonical = fs::weakly_canonical(entry.directory, ec);
        if (!seen.insert((ec ? entry.directory : canonical).string()).second) {
            return;
        }
        out.push_back(std::move(entry));
    };
    // The script's directory first, as Python's sys.path[0].
    if (!o.script.empty()) {
        add(cxx::absolute(o.script).parent_path(), "script");
    } else {
        add(fs::current_path(), "cwd");
    }
    for (const auto &d : o.module_paths_cli) {
        add(d, "cli");
    }
    for (const auto &d : split_list(env("CXX_MODULE_PATH"))) {
        // A relative entry is relative to the working directory, as for
        // PATH; an empty one is ignored (not ".").
        add(d, "env");
    }
    for (const auto &d : o.module_paths_script) {
        add(d, "script-config");
    }
    for (const auto &d : o.module_paths_directory) {
        add(d, "directory-config");
    }
    for (const auto &d : o.module_paths_config) {
        add(d, "config");
    }
    if (o.default_module_paths) {
        const auto data_home = xdg("XDG_DATA_HOME", ".local/share");
        add(data_home / "cxx" / "modules", "default");
        // Packages published by cxx_make_module --publish: one directory
        // each (a manifest and pkgconfig/), listed once, sorted.
        const auto registry = data_home / "cxx_execute" / "packages";
        std::error_code ec;
        Strings packages;
        for (fs::directory_iterator it(registry, ec), end; !ec && it != end;
             it.increment(ec)) {
            auto name = it->path().filename().string();
            if (!name.starts_with('.') && it->is_directory(ec)) {
                packages.push_back(it->path().string());
            }
        }
        std::ranges::sort(packages);
        for (const auto &p : packages) {
            add(p, "registry");
        }
        auto dirs = env("XDG_DATA_DIRS");
        for (const auto &d :
             split_list(dirs.empty() ? "/usr/local/share:/usr/share" : dirs)) {
            if (!d.empty() && fs::path(d).is_absolute()) {
                add(fs::path(d) / "cxx" / "modules", "default");
            }
        }
    }
    return out;
}

bool installed_module_origin(std::string_view origin) {
    return origin == "default" || origin == "registry";
}

} // namespace cxx
