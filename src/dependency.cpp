#include "cxx_execute.hpp"
#include <algorithm>
#include <functional>
#include <sstream>
#include <sys/stat.h>
#include <unordered_map>

namespace cxx {
std::set<std::string> observed_directories(const Manifest &manifest) {
    std::set<std::string> paths;
    for (const auto &[path, signature] : manifest.dirs) {
        auto fields = unpack(signature);
        if (fields.size() == 2 && fields[1] != "missing") {
            paths.insert(fields[1]);
        }
    }
    return paths;
}

std::string Manifest::serialize() const {
    Strings entries{std::string(format_version), pack(extra)};
    std::set<std::string> seen;
    for (const auto &f : files) {
        auto entry = pack({"f", f.path, f.stat, f.link, f.digest});
        if (seen.insert(entry).second) {
            entries.push_back(std::move(entry));
        }
    }

    for (const auto &[p, s] : dirs) {
        auto entry = pack({"d", p, s});
        if (seen.insert(entry).second) {
            entries.push_back(std::move(entry));
        }
    }
    return pack(entries);
}

Manifest Manifest::parse(std::string_view data) {
    auto entries = unpack(data);
    if (entries.size() < 2 || entries[0] != format_version) {
        throw Error("unknown cache format");
    }

    Manifest result;
    result.extra = unpack(entries[1]);
    for (std::size_t i = 2; i < entries.size(); ++i) {
        auto e = unpack(entries[i]);
        if (e.size() == 5 && e[0] == "f") {
            result.files.push_back({e[1], e[2], e[3], e[4]});
        } else if (e.size() == 3 && e[0] == "d") {
            result.dirs.emplace_back(e[1], e[2]);
        } else {
            throw Error("invalid manifest entry");
        }
    }
    return result;
}

bool Manifest::valid(std::string &reason, bool &refreshed) {
    refreshed = false;

    // Resolve each ancestor once per validation. Every leaf is still inspected;
    // symlinks retain canonical-path validation, including their target chains.
    std::unordered_map<std::string, std::string> resolved;
    std::function<std::string(const fs::path &)> canonical =
        [&](const fs::path &path) -> std::string {
        auto name = path.string();
        if (auto found = resolved.find(name); found != resolved.end()) {
            return found->second;
        }
        if (path == path.root_path()) {
            return name;
        }
        struct stat status{};
        std::string result = "missing";
        if (::lstat(path.c_str(), &status) == 0) {
            if (S_ISLNK(status.st_mode)) {
                result = link_fingerprint(path);
            } else {
                auto parent = canonical(path.parent_path());
                if (parent != "missing") {
                    result =
                        path.filename().empty()
                            ? parent
                            : (fs::path(parent) / path.filename()).string();
                }
            }
        }
        resolved.emplace(name, result);
        return result;
    };

    for (const auto &[path, signature] : dirs) {
        if (pack({fingerprint(path), canonical(path)}) != signature) {
            reason = "search directory changed: " + path;
            return false;
        }
    }

    for (auto &f : files) {
        auto now = fingerprint(f.path);
        if (now == "missing" || canonical(f.path) != f.link) {
            reason = "dependency missing or symlink changed: " + f.path;
            return false;
        }
        if (now != f.stat) {
            if (!fs::is_regular_file(f.path) || file_hash(f.path) != f.digest ||
                fingerprint(f.path) != now) {
                reason = "dependency changed: " + f.path;
                return false;
            }
            f.stat = now;
            refreshed = true;
        }
    }
    return true;
}

void Manifest::add_file(const fs::path &path) {
    auto p = cxx::absolute(path).string();
    if (std::ranges::any_of(files,
                            [&](const auto &f) { return f.path == p; })) {
        return;
    }
    if (!fs::is_regular_file(p)) {
        throw Error("untrackable dependency: " + p);
    }

    auto before = fingerprint(p);
    auto digest = file_hash(p);
    if (fingerprint(p) != before) {
        throw Error("dependency changed while hashing: " + p);
    }
    files.push_back({p, before, link_fingerprint(p), digest});
}

void Manifest::add_directories(const Strings &roots, const fs::path &excluded) {
    std::set<std::string> recorded;
    std::set<std::string> traversed;
    for (const auto &[path, sig] : dirs) {
        (void)sig;
        recorded.insert(path);
    }

    auto record = [&](const fs::path &p) {
        auto path = cxx::absolute(p).string();
        if (recorded.insert(path).second) {
            dirs.emplace_back(
                path, pack({fingerprint(path), link_fingerprint(path)}));
        }
        if (dirs.size() > 20000) {
            throw Error("include search exceeds 20000 directories; persistent "
                        "cache disabled");
        }
    };

    std::vector<fs::path> pending;
    for (const auto &root : roots) {
        pending.push_back(cxx::absolute(root.empty() ? "." : root));
    }

    while (!pending.empty()) {
        auto path = pending.back();
        pending.pop_back();
        if (within(path, excluded)) {
            continue;
        }
        record(path);
        std::error_code ec;
        if (!fs::is_directory(path, ec)) {
            auto parent = path.parent_path();
            while (!parent.empty() && !fs::exists(parent)) {
                record(parent);
                parent = parent.parent_path();
            }
            if (!parent.empty()) {
                record(parent);
            }
            continue;
        }

        auto resolved = fs::canonical(path, ec);
        if (ec) {
            throw Error("cannot resolve include search directory: " +
                        path.string());
        }
        if (within(resolved, excluded) ||
            !traversed.insert(resolved.string()).second) {
            continue;
        }
        for (const auto &entry : fs::directory_iterator(path)) {
            if (entry.is_directory(ec)) {
                pending.push_back(entry.path());
            } else if (ec) {
                throw Error("cannot inspect include search directory: " +
                            path.string());
            }
        }
    }
}

Strings dependencies(std::string_view contents) {
    if (contents.find('\0') != std::string_view::npos) {
        throw Error("NUL in dependency file");
    }

    std::string joined;
    for (std::size_t i = 0; i < contents.size(); ++i) {
        if (contents[i] == '\\' && i + 1 < contents.size() &&
            contents[i + 1] == '\n') {
            ++i;
            joined += ' ';
        } else if (contents[i] == '\\' && i + 2 < contents.size() &&
                   contents[i + 1] == '\r' && contents[i + 2] == '\n') {
            i += 2;
            joined += ' ';
        } else {
            joined += contents[i];
        }
    }

    std::size_t colon = std::string::npos;
    for (std::size_t i = 0; i < joined.size(); ++i) {
        if (joined[i] == '\\' && i + 1 < joined.size()) {
            ++i;
            continue;
        }
        if (joined[i] == ':') {
            colon = i;
            break;
        }
    }
    if (colon == std::string::npos) {
        throw Error("dependency file has no target");
    }

    auto end = joined.find('\n', colon);
    std::string_view body(joined.data() + colon + 1,
                          (end == std::string::npos ? joined.size() : end) -
                              colon - 1);

    Strings result;
    std::string word;
    for (std::size_t i = 0; i < body.size(); ++i) {
        char c = body[i];
        if (c == '\\' && i + 1 < body.size() &&
            std::string_view(" \t#:\\").find(body[i + 1]) !=
                std::string_view::npos) {
            word += body[++i];
        } else if (c == '$' && i + 1 < body.size() && body[i + 1] == '$') {
            word += '$';
            ++i;
        } else if (c == ' ' || c == '\t' || c == '\r') {
            if (!word.empty()) {
                result.push_back(word);
                word.clear();
            }
        } else {
            word += c;
        }
    }
    if (!word.empty()) {
        result.push_back(word);
    }
    if (result.empty()) {
        throw Error("empty dependency file");
    }

    // GNU ld/lld append phony rules. Anything else is ambiguous (e.g. a newline
    // in a filename).
    if (end != std::string::npos) {
        std::istringstream tail(joined.substr(end + 1));
        std::string line;
        while (std::getline(tail, line)) {
            line = trim(line);
            if (!line.empty() && line.back() != ':') {
                throw Error("ambiguous dependency file (possibly a newline in "
                            "a filename)");
            }
        }
    }
    return result;
}

bool volatile_source(std::string_view contents, bool system) {
    // This is a conservative cacheability filter, not an include parser.
    // Splicing is removed before looking for tokens; false positives only
    // disable caching.
    std::string normalized;
    for (std::size_t i = 0; i < contents.size(); ++i) {
        if (contents[i] == '\\' && i + 1 < contents.size() &&
            contents[i + 1] == '\n') {
            ++i;
        } else if (contents[i] == '\\' && i + 2 < contents.size() &&
                   contents[i + 1] == '\r' && contents[i + 2] == '\n') {
            i += 2;
        } else {
            normalized += contents[i];
        }
    }

    for (const auto *token : {"__TIME__", "__DATE__", "__TIMESTAMP__"}) {
        if (normalized.find(token) != std::string::npos) {
            return true;
        }
    }
    if (!system) {
        for (const auto *token :
             {"__has_include", "##", "%:%:", "#embed", ".incbin"}) {
            if (normalized.find(token) != std::string::npos) {
                return true;
            }
        }
    }
    return false;
}

} // namespace cxx
