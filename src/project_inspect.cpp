#include "project_inspect.hpp"
#include "internal.hpp"
#include "json.hpp"
#include <algorithm>
#include <set>
#include <sstream>

namespace cxx::inspect {
namespace {

constexpr std::size_t kMaxHeaders = 20000;

bool header_extension(const fs::path &path) {
    auto ext = path.extension().string();
    return ext == ".h" || ext == ".hh" || ext == ".hpp" || ext == ".hxx" ||
           ext == ".h++" || ext == ".H";
}

std::string lower(std::string_view text) {
    std::string out(text);
    for (auto &c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

// Names a package's headers are likely to use: "xlnt", "curl" for
// "libcurl", "cpprequests".
Strings name_variants(std::string_view name) {
    Strings out{lower(name)};
    if (out.front().starts_with("lib") && out.front().size() > 3) {
        out.push_back(out.front().substr(3));
    }
    for (char separator : {'_', '-'}) {
        auto cut = out.front().find(separator);
        if (cut != std::string::npos && cut > 0) {
            out.push_back(out.front().substr(0, cut));
        }
    }
    for (auto suffix : {"-modules", "-dev"}) {
        if (out.front().ends_with(suffix)) {
            out.push_back(out.front().substr(0, out.front().size() -
                                                    std::string_view(suffix).size()));
        }
    }
    return out;
}

bool shared_include_dir(const fs::path &dir) {
    auto s = dir.lexically_normal().string();
    while (s.size() > 1 && s.ends_with('/')) {
        s.pop_back();
    }
    return s == "/usr/include" || s == "/usr/local/include" ||
           s == "/include" || s.starts_with("/usr/include/") ||
           s.starts_with("/usr/lib/gcc/");
}

std::string first_line(const std::string &text) {
    auto t = trim(text);
    auto nl = t.find('\n');
    return nl == std::string::npos ? t : t.substr(0, nl);
}

void list_headers(const fs::path &dir, Strings &out, Strings &notes) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        return;
    }
    std::size_t visited = 0;
    for (fs::recursive_directory_iterator it(
             dir, fs::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
        if (++visited > 10 * kMaxHeaders) {
            notes.push_back("header listing of " + dir.string() +
                            " stopped: too many entries");
            return;
        }
        std::error_code st;
        if (it->is_regular_file(st) && header_extension(it->path())) {
            out.push_back(it->path().lexically_normal().string());
            if (out.size() > kMaxHeaders) {
                notes.push_back("header listing of " + dir.string() +
                                " stopped at " + std::to_string(kMaxHeaders));
                return;
            }
        }
    }
}

// Headers of a package whose include directory is shared with others
// (/usr/include): the subdirectory or files named like the package.
void list_named_headers(const fs::path &dir, const std::string &name,
                        Strings &out, Strings &notes) {
    std::error_code ec;
    bool found = false;
    for (const auto &variant : name_variants(name)) {
        for (const auto &entry : fs::directory_iterator(dir, ec)) {
            auto stem = lower(entry.path().stem().string());
            auto file = lower(entry.path().filename().string());
            if (entry.is_directory(ec) && file == variant) {
                list_headers(entry.path(), out, notes);
                found = true;
            } else if (entry.is_regular_file(ec) && stem == variant &&
                       header_extension(entry.path())) {
                out.push_back(entry.path().string());
                found = true;
            }
        }
        if (found) {
            break;
        }
    }
    if (!found) {
        notes.push_back("include directory " + dir.string() +
                        " is shared with other packages and holds nothing "
                        "named like '" + name + "': pass the headers explicitly");
    } else {
        notes.push_back("include directory " + dir.string() +
                        " is shared with other packages: only the entries "
                        "named like '" + name + "' are taken as its headers");
    }
}

Strings split_words(const std::string &text) { return split_args(trim(text)); }

void find_libraries(Project &p, const Strings &dirs, const Strings &names) {
    std::set<std::string> seen;
    bool shared = false, archive = false;
    for (const auto &name : names) {
        for (const auto &dir : dirs) {
            for (auto file : {"lib" + name + ".so", "lib" + name + ".a"}) {
                fs::path candidate = fs::path(dir) / file;
                std::error_code ec;
                if (fs::exists(candidate, ec) && seen.insert(candidate).second) {
                    p.libraries.push_back(candidate.string());
                    (file.ends_with(".a") ? archive : shared) = true;
                }
            }
        }
    }
    p.library_type = shared && archive ? "both"
                     : shared          ? "shared"
                     : archive         ? "static"
                     : names.empty()   ? "header-only"
                                       : "unknown";
}

void find_cmake_configs(Project &p, const Strings &roots) {
    auto variants = name_variants(p.name);
    for (const auto &root : roots) {
        std::error_code ec;
        if (!fs::is_directory(root, ec)) {
            continue;
        }
        for (const auto &entry : fs::directory_iterator(root, ec)) {
            if (!entry.is_directory(ec)) {
                continue;
            }
            auto dirname = lower(entry.path().filename().string());
            if (std::ranges::find(variants, dirname) == variants.end()) {
                continue;
            }
            for (const auto &file : fs::directory_iterator(entry.path(), ec)) {
                auto f = lower(file.path().filename().string());
                if (f.ends_with("config.cmake") && !f.ends_with("version.cmake")) {
                    p.cmake_configs.push_back(file.path().string());
                }
            }
        }
    }
    std::ranges::sort(p.cmake_configs);
}

// The module interfaces a package announces: pkg-config variables (the
// CppRequests convention) and its manifest.
void announced_modules(Project &p, const Strings &path) {
    auto var = [&](const std::string &name) {
        auto r = pkg_config({"--variable=" + name, p.pkg_config}, path);
        return r.code == 0 ? first_line(r.output) : std::string();
    };
    std::set<std::string> names;
    for (const auto &name : split_words(var("cxx_modules"))) {
        std::string key = name;
        std::ranges::replace(key, '.', '_');
        std::ranges::replace(key, '-', '_');
        auto source = var("cxx_module_" + key);
        if (!source.empty() && names.insert(name).second) {
            p.modules.push_back({name, fs::path(source).lexically_normal().string(),
                                 "pkg-config variable cxx_module_" + key});
        }
    }
    auto manifest = var("cxx_modules_manifest");
    if (manifest.empty()) {
        return;
    }
    try {
        auto doc = json::parse(read_file(manifest));
        const auto *modules = doc.find("modules");
        if (modules == nullptr || !modules->is_array()) {
            return;
        }
        for (const auto &m : modules->array()) {
            const auto *name = m.find("logical-name");
            const auto *source = m.find("source-path");
            if (name == nullptr || source == nullptr || !name->is_string() ||
                !source->is_string() || names.contains(name->string())) {
                continue;
            }
            auto file = fs::path(manifest).parent_path() / source->string();
            names.insert(name->string());
            p.modules.push_back({name->string(), file.lexically_normal().string(),
                                 "manifest " + fs::path(manifest).lexically_normal().string()});
        }
    } catch (const Error &e) {
        p.notes.push_back("module manifest " + manifest +
                          " not read: " + e.what());
    }
}

void umbrella_headers(Project &p) {
    auto variants = name_variants(p.name);
    for (const auto &h : p.headers) {
        auto stem = lower(fs::path(h).stem().string());
        if (std::ranges::find(variants, stem) != variants.end()) {
            auto spelled = header_spelling(h, p.include_dirs);
            if (!spelled.empty()) {
                p.umbrella.push_back(spelled);
            }
        }
    }
    std::ranges::sort(p.umbrella, [](const auto &a, const auto &b) {
        return a.size() != b.size() ? a.size() < b.size() : a < b;
    });
}

void from_pkg_config(Project &p, const std::string &name, const Strings &path) {
    if (pkg_config_executable().empty()) {
        throw Error("pkg-config is not installed", 2);
    }
    if (auto r = pkg_config({"--exists", "--print-errors", name}, path);
        r.code != 0) {
        throw Error("pkg-config package '" + name + "' not found" +
                        (r.stderr_output.empty() ? std::string()
                                                 : ": " + first_line(r.stderr_output)),
                    2);
    }
    p.pkg_config = name;
    p.pkg_config_path = path;
    if (p.name.empty()) {
        p.name = name;
    }
    p.version = first_line(pkg_config({"--modversion", name}, path).output);
    p.cflags = split_words(pkg_config({"--cflags", name}, path).output);
    p.libs = split_words(pkg_config({"--libs", name}, path).output);
    auto variable = [&](const std::string &module, const std::string &var) {
        return first_line(pkg_config({"--variable=" + var, module}, path).output);
    };
    // Requires closure, the package first.
    Strings frontier{name};
    std::set<std::string> seen;
    while (!frontier.empty()) {
        Strings next;
        for (const auto &module : frontier) {
            if (!seen.insert(module).second) {
                continue;
            }
            if (module != name) {
                p.requires_.push_back(module);
            }
            auto dir = variable(module, "pcfiledir");
            if (!dir.empty()) {
                p.pc_files.push_back((fs::path(dir) / (module + ".pc")).string());
            }
            // One "name [op version]" line per requirement.
            std::istringstream lines(
                pkg_config({"--print-requires", module}, path).output);
            for (std::string line; std::getline(lines, line);) {
                auto words = split_words(line);
                if (!words.empty()) {
                    next.push_back(words.front());
                }
            }
        }
        frontier = next;
    }
    // The package's own include directories: its -I flags minus those of
    // its Requires (traversal depth options differ between pkg-config
    // implementations). System directories, which pkg-config hides, are
    // asked for when nothing else is declared.
    auto include_flags = [&](const std::string &module, bool system) {
        Strings dirs;
        auto r = system ? pkg_config({"--cflags-only-I", module}, path,
                                     {"PKG_CONFIG_ALLOW_SYSTEM_CFLAGS=1"})
                        : pkg_config({"--cflags-only-I", module}, path);
        for (const auto &flag : split_words(r.output)) {
            if (flag.starts_with("-I") && flag.size() > 2) {
                dirs.push_back(fs::path(flag.substr(2)).lexically_normal().string());
            }
        }
        return dirs;
    };
    std::set<std::string> inherited;
    Strings direct;
    {
        std::istringstream lines(pkg_config({"--print-requires", name}, path).output);
        for (std::string line; std::getline(lines, line);) {
            auto words = split_words(line);
            if (!words.empty()) {
                direct.push_back(words.front());
            }
        }
    }
    for (bool system : {false, true}) {
        for (const auto &req : direct) {
            for (auto &d : include_flags(req, system)) {
                inherited.insert(d);
            }
        }
        for (auto &d : include_flags(name, system)) {
            if (!inherited.contains(d) &&
                std::ranges::find(p.include_dirs, d) == p.include_dirs.end()) {
                p.include_dirs.push_back(d);
            }
        }
        if (!p.include_dirs.empty()) {
            break;
        }
    }
    for (const auto &flag : p.cflags) {
        if (flag.starts_with("-D") || flag.starts_with("-U")) {
            p.definitions.push_back(flag);
        }
    }
    auto includedir = variable(name, "includedir");
    if (!includedir.empty()) {
        auto normal = fs::path(includedir).lexically_normal().string();
        if (std::ranges::find(p.include_dirs, normal) == p.include_dirs.end() &&
            std::ranges::none_of(p.include_dirs, [&](const std::string &d) {
                return within(d, normal);
            })) {
            p.include_dirs.push_back(normal);
        }
    }
    p.library_dir = variable(name, "libdir");
    if (!p.library_dir.empty()) {
        p.library_dir = fs::path(p.library_dir).lexically_normal().string();
        p.library_dir_is_default = default_library_dir(p.library_dir);
    }
    Strings lib_dirs, lib_names;
    for (const auto &flag : p.libs) {
        if (flag.starts_with("-L") && flag.size() > 2) {
            lib_dirs.push_back(fs::path(flag.substr(2)).lexically_normal().string());
        } else if (flag.starts_with("-l") && flag.size() > 2) {
            lib_names.push_back(flag.substr(2));
        }
    }
    if (!p.library_dir.empty()) {
        lib_dirs.push_back(p.library_dir);
    }
    // Only the package's own libraries (the first -l names before those
    // of Requires are not distinguishable in --libs, so ask without them).
    Strings own_names;
    for (const auto &flag : split_words(
             pkg_config({"--libs-only-l", "--maximum-traverse-depth=1", name},
                        path).output)) {
        if (flag.starts_with("-l")) {
            own_names.push_back(flag.substr(2));
        }
    }
    find_libraries(p, lib_dirs, own_names.empty() ? lib_names : own_names);
    for (const auto &dir : p.include_dirs) {
        if (shared_include_dir(dir)) {
            list_named_headers(dir, name, p.headers, p.notes);
        } else {
            list_headers(dir, p.headers, p.notes);
        }
    }
    if (!p.library_dir.empty()) {
        find_cmake_configs(p, {(fs::path(p.library_dir) / "cmake").string(),
                               (fs::path(p.library_dir).parent_path() / "share" /
                                "cmake").string()});
    }
    announced_modules(p, path);
}

Strings pc_dirs_under(const fs::path &prefix) {
    Strings dirs;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(prefix, ec)) {
        auto name = entry.path().filename().string();
        if (entry.is_directory(ec) &&
            (name.starts_with("lib") || name == "share")) {
            auto pc = entry.path() / "pkgconfig";
            if (fs::is_directory(pc, ec)) {
                dirs.push_back(pc.string());
            }
            // lib/<multiarch>/pkgconfig
            for (const auto &sub : fs::directory_iterator(entry.path(), ec)) {
                auto pc2 = sub.path() / "pkgconfig";
                if (sub.is_directory(ec) && sub.path().filename() != "pkgconfig" &&
                    fs::is_directory(pc2, ec)) {
                    dirs.push_back(pc2.string());
                }
            }
        }
    }
    if (fs::is_directory(prefix / "pkgconfig", ec)) {
        dirs.push_back((prefix / "pkgconfig").string());
    }
    std::ranges::sort(dirs);
    return dirs;
}

void source_tree(Project &p, const fs::path &root) {
    p.origin = "source-tree";
    if (p.name.empty()) {
        p.name = root.filename().string();
    }
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(root, ec)) {
        if (!entry.is_directory(ec)) {
            continue;
        }
        auto dir = entry.path();
        auto cc = dir / "compile_commands.json";
        if (fs::exists(cc, ec)) {
            p.compile_commands.push_back(cc.string());
        }
        auto reply = dir / ".cmake" / "api" / "v1" / "reply";
        if (fs::is_directory(reply, ec)) {
            for (const auto &f : fs::directory_iterator(reply, ec)) {
                if (f.path().filename().string().starts_with("index-")) {
                    p.file_api_replies.push_back(f.path().string());
                }
            }
        }
    }
    if (fs::exists(root / "compile_commands.json", ec)) {
        p.compile_commands.push_back((root / "compile_commands.json").string());
    }
    std::ranges::sort(p.compile_commands);
    std::ranges::sort(p.file_api_replies);
    if (fs::is_directory(root / "include", ec)) {
        p.include_dirs.push_back((root / "include").string());
        list_headers(root / "include", p.headers, p.notes);
    }
    p.library_type = "unknown";
    p.notes.push_back(
        "source tree without an installed package: its private build flags "
        "are not a consumer's; build and install it explicitly into a "
        "private prefix (--build-install) or point to an installed prefix");
}

} // namespace

std::string pkg_config_executable() {
    for (const auto &candidate :
         {env("PKG_CONFIG"), std::string("pkg-config"), std::string("pkgconf")}) {
        if (candidate.empty()) {
            continue;
        }
        try {
            return find_executable(candidate);
        } catch (const Error &) {
        }
    }
    return {};
}

Result pkg_config(const Strings &args, const Strings &path,
                  const Strings &environment) {
    static const std::string exe = pkg_config_executable();
    if (exe.empty()) {
        return Result{127, {}, "pkg-config is not installed", false};
    }
    ProcessSpec spec;
    spec.args = {exe};
    append(spec.args, args);
    spec.merge_output = false;
    spec.environment = environment;
    if (!path.empty()) {
        std::string value;
        for (const auto &dir : path) {
            value += (value.empty() ? "" : ":") + dir;
        }
        if (auto existing = env("PKG_CONFIG_PATH"); !existing.empty()) {
            value += ":" + existing;
        }
        spec.environment.push_back("PKG_CONFIG_PATH=" + value);
    }
    return process(spec);
}

std::string header_spelling(const fs::path &header, const Strings &include_dirs) {
    std::string best;
    for (const auto &dir : include_dirs) {
        if (!within(header, dir)) {
            continue;
        }
        auto rel = header.lexically_normal().lexically_relative(
            fs::path(dir).lexically_normal());
        auto spelled = "<" + rel.generic_string() + ">";
        if (best.empty() || spelled.size() < best.size()) {
            best = spelled;
        }
    }
    return best;
}

bool default_library_dir(const fs::path &dir) {
    auto s = dir.lexically_normal().string();
    while (s.size() > 1 && s.ends_with('/')) {
        s.pop_back();
    }
    for (std::string_view base : {"/lib", "/usr/lib", "/lib64", "/usr/lib64",
                                  "/usr/local/lib"}) {
        if (s == base) {
            return true;
        }
        // Multiarch directories: /usr/lib/x86_64-linux-gnu.
        if (s.starts_with(std::string(base) + "/") &&
            s.find('/', base.size() + 1) == std::string::npos &&
            s.find("-linux-") != std::string::npos) {
            return true;
        }
    }
    return false;
}

Project inspect(const Request &request) {
    Project p;
    Strings path = request.pkg_config_path;
    std::error_code ec;
    const fs::path target =
        request.path.empty() ? fs::path() : cxx::absolute(request.path);
    if (!request.package.empty() && target.empty()) {
        p.origin = "pkg-config";
        from_pkg_config(p, request.package, path);
    } else if (target.empty()) {
        throw Error("nothing to inspect: give a path or --package", 2);
    } else if (fs::is_regular_file(target, ec) && target.extension() == ".pc") {
        p.origin = "pkg-config";
        path.insert(path.begin(), target.parent_path().string());
        from_pkg_config(p, target.stem().string(), path);
    } else if (fs::is_regular_file(target, ec)) {
        p.origin = "headers";
        p.name = target.stem().string();
        // The include directory: the nearest ancestor called "include",
        // otherwise the header's own directory.
        fs::path dir = target.parent_path();
        for (auto a = target.parent_path(); a.has_relative_path(); a = a.parent_path()) {
            if (a.filename() == "include") {
                dir = a;
                break;
            }
        }
        p.include_dirs.push_back(dir.string());
        p.headers.push_back(target.lexically_normal().string());
        p.library_type = "unknown";
        p.notes.push_back("no package metadata: libraries and flags must be "
                          "given explicitly");
    } else if (fs::is_directory(target, ec)) {
        auto pcs = pc_dirs_under(target);
        Strings candidates;
        for (const auto &dir : pcs) {
            for (const auto &entry : fs::directory_iterator(dir, ec)) {
                if (entry.path().extension() == ".pc") {
                    candidates.push_back(entry.path().stem().string());
                }
            }
        }
        std::ranges::sort(candidates);
        candidates.erase(std::ranges::unique(candidates).begin(), candidates.end());
        if (!request.package.empty() || !candidates.empty()) {
            std::string name = request.package;
            if (name.empty() && candidates.size() == 1) {
                name = candidates.front();
            }
            if (name.empty()) {
                std::string list;
                for (const auto &c : candidates) {
                    list += (list.empty() ? "" : ", ") + c;
                }
                throw Error("several pkg-config packages under " + target.string() +
                                " (" + list + "): choose one with --package",
                            2);
            }
            p.origin = "prefix";
            path.insert(path.begin(), pcs.begin(), pcs.end());
            from_pkg_config(p, name, path);
        } else if (fs::exists(target / "CMakeLists.txt", ec)) {
            source_tree(p, target);
        } else {
            p.origin = "headers";
            p.name = target.filename().string();
            if (p.name == "include") {
                p.name = target.parent_path().filename().string();
            }
            p.include_dirs.push_back(target.string());
            list_headers(target, p.headers, p.notes);
            p.library_type = "unknown";
            p.notes.push_back("no package metadata: libraries and flags must "
                              "be given explicitly");
        }
    } else {
        throw Error("cannot inspect " + target.string() + ": not found", 2);
    }
    std::ranges::sort(p.headers);
    p.headers.erase(std::ranges::unique(p.headers).begin(), p.headers.end());
    umbrella_headers(p);
    if (p.headers.empty()) {
        p.notes.push_back("no public header found");
    }
    return p;
}

std::string Project::json() const {
    std::ostringstream out;
    auto list = [&](const Strings &items) {
        out << '[';
        for (std::size_t i = 0; i < items.size(); ++i) {
            out << (i ? ", " : "") << json::quote(items[i]);
        }
        out << ']';
    };
    out << "{\n  \"name\": " << json::quote(name)
        << ",\n  \"version\": " << json::quote(version)
        << ",\n  \"origin\": " << json::quote(origin)
        << ",\n  \"pkg_config\": " << json::quote(pkg_config)
        << ",\n  \"pc_files\": ";
    list(pc_files);
    out << ",\n  \"include_dirs\": ";
    list(include_dirs);
    out << ",\n  \"umbrella\": ";
    list(umbrella);
    out << ",\n  \"headers\": " << headers.size() << ",\n  \"cflags\": ";
    list(cflags);
    out << ",\n  \"libs\": ";
    list(libs);
    out << ",\n  \"definitions\": ";
    list(definitions);
    out << ",\n  \"requires\": ";
    list(requires_);
    out << ",\n  \"libraries\": ";
    list(libraries);
    out << ",\n  \"library_type\": " << json::quote(library_type)
        << ",\n  \"library_dir\": " << json::quote(library_dir)
        << ",\n  \"library_dir_is_default\": "
        << (library_dir_is_default ? "true" : "false")
        << ",\n  \"cmake_configs\": ";
    list(cmake_configs);
    out << ",\n  \"compile_commands\": ";
    list(compile_commands);
    out << ",\n  \"file_api_replies\": ";
    list(file_api_replies);
    out << ",\n  \"modules\": [";
    for (std::size_t i = 0; i < modules.size(); ++i) {
        out << (i ? ", " : "") << "{\"name\": " << json::quote(modules[i].name)
            << ", \"source\": " << json::quote(modules[i].source)
            << ", \"origin\": " << json::quote(modules[i].origin) << '}';
    }
    out << "],\n  \"notes\": ";
    list(notes);
    out << "\n}\n";
    return out.str();
}

} // namespace cxx::inspect
