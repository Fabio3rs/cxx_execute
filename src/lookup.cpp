// IncludeLookups: the include lookups a compilation could have made,
// observed candidate by candidate (see cxx_execute.hpp).
#include "internal.hpp"
#include <algorithm>
#include <sys/stat.h>

namespace cxx {
namespace {
// Far above a real translation unit (a large Boost one probes a few tens
// of thousands of candidates), far below a tree traversal.
constexpr std::size_t kMaxProbes = 250000;
constexpr int kMaxMacroDepth = 8;

bool identifier_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

bool identifier_part(char c) {
    return identifier_start(c) || (c >= '0' && c <= '9');
}

// Line splices joined and comments replaced by a space (newlines kept);
// string and character literals are kept, ending at the end of their line.
std::string without_comments(std::string_view text) {
    std::string joined;
    joined.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == '\n') {
            ++i;
        } else if (text[i] == '\\' && i + 2 < text.size() &&
                   text[i + 1] == '\r' && text[i + 2] == '\n') {
            i += 2;
        } else {
            joined += text[i];
        }
    }

    std::string out;
    out.reserve(joined.size());
    char quote = 0;
    for (std::size_t i = 0; i < joined.size(); ++i) {
        const char c = joined[i];
        if (quote != 0) {
            out += c;
            if (c == '\\' && i + 1 < joined.size() && joined[i + 1] != '\n') {
                out += joined[++i];
            } else if (c == quote || c == '\n') {
                quote = 0;
            }
            continue;
        }
        if (c == '/' && i + 1 < joined.size() && joined[i + 1] == '/') {
            while (i < joined.size() && joined[i] != '\n') {
                ++i;
            }
            out += ' ';
            if (i < joined.size()) {
                out += '\n';
            }
            continue;
        }
        if (c == '/' && i + 1 < joined.size() && joined[i + 1] == '*') {
            i += 2;
            while (i < joined.size() &&
                   !(joined[i] == '*' && i + 1 < joined.size() &&
                     joined[i + 1] == '/')) {
                if (joined[i] == '\n') {
                    out += '\n';
                }
                ++i;
            }
            ++i;
            out += ' ';
            continue;
        }
        // A digit separator (1'000) is not a character literal.
        if (c == '"' ||
            (c == '\'' && (out.empty() || !identifier_part(out.back())))) {
            quote = c;
        }
        out += c;
    }
    return out;
}

void skip_spaces(std::string_view s, std::size_t &i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\v' ||
                            s[i] == '\f' || s[i] == '\r')) {
        ++i;
    }
}

std::string_view identifier_at(std::string_view s, std::size_t &i) {
    const auto begin = i;
    if (i < s.size() && identifier_start(s[i])) {
        while (i < s.size() && identifier_part(s[i])) {
            ++i;
        }
    }
    return s.substr(begin, i - begin);
}

// A header name at i ("x.h" or <x.h>), with its delimiters; empty if none.
std::string header_name_at(std::string_view s, std::size_t &i) {
    if (i >= s.size() || (s[i] != '<' && s[i] != '"')) {
        return {};
    }
    const char close = s[i] == '<' ? '>' : '"';
    const auto end = s.find(close, i + 1);
    if (end == std::string_view::npos ||
        s.substr(i, end - i).find('\n') != std::string_view::npos) {
        return {};
    }
    auto name = std::string(s.substr(i, end + 1 - i));
    i = end + 1;
    return name;
}

bool lookup_query(std::string_view name) {
    return name == "__has_include" || name == "__has_include_next" ||
           name == "__has_embed";
}

std::string join(const std::string &directory, std::string_view spelling) {
    if (directory.ends_with('/')) {
        return directory + std::string(spelling);
    }
    return directory + "/" + std::string(spelling);
}

// The path below directory (both absolute and normal), or empty.
std::string relative_below(const std::string &path,
                           const std::string &directory) {
    if (directory == "/") {
        return path.size() > 1 ? path.substr(1) : std::string();
    }
    if (path.size() > directory.size() + 1 && path.starts_with(directory) &&
        path[directory.size()] == '/') {
        return path.substr(directory.size() + 1);
    }
    return {};
}

std::string normal(const std::string &path) {
    return cxx::absolute(path).string();
}
} // namespace

PathState path_state(const std::string &path) {
    struct stat s{};
    if (::stat(path.c_str(), &s) != 0) {
        metrics::count(metrics::Counter::NegativeLookups);
        return PathState::Absent;
    }
    metrics::count(metrics::Counter::PositiveLookups);
    return S_ISDIR(s.st_mode) ? PathState::Directory : PathState::File;
}

IncludeLookups::IncludeLookups(const Strings &search, fs::path excluded,
                               bool gcc)
    : excluded_(std::move(excluded)), gcc_(gcc) {
    std::set<std::string> seen;
    for (const auto &directory : search) {
        auto d = normal(directory.empty() ? "." : directory);
        if (seen.insert(d).second) {
            search_states_.push_back(path_state(d));
            search_.push_back(std::move(d));
        }
    }
    if (gcc_) {
        forced_.emplace_back("<stdc-predef.h>");
    }
}

void IncludeLookups::add_forced(const Strings &flags) {
    for (std::size_t i = 0; i < flags.size(); ++i) {
        for (std::string_view option : {"-include", "-imacros"}) {
            if (flags[i] == option && i + 1 < flags.size()) {
                forced_.push_back('"' + flags[++i] + '"');
                break;
            }
            if (flags[i].starts_with(option) &&
                flags[i].size() > option.size()) {
                forced_.push_back('"' + flags[i].substr(option.size()) + '"');
                break;
            }
        }
    }
}

void IncludeLookups::observe_search(Manifest &manifest) const {
    for (std::size_t i = 0; i < search_.size(); ++i) {
        if (excluded_.empty() || !within(search_[i], excluded_)) {
            manifest.add_probe({search_[i], search_states_[i]});
        }
    }
}

void IncludeLookups::add_source(const fs::path &path,
                                std::string_view contents) {
    files_.push_back({normal(path), without_comments(contents), true});
}

void IncludeLookups::add_file(const fs::path &path, std::string_view contents) {
    files_.push_back({normal(path), without_comments(contents), false});
}

void IncludeLookups::record(Manifest &manifest, const InputWindow &window) {
    // Object-like macros: their literal header names, or the identifiers
    // they expand to (every definition counts: a superset).
    std::map<std::string, Strings, std::less<>> definitions;
    // Function-like macros forwarding a parameter to a lookup query.
    std::set<std::string, std::less<>> aliases;

    struct Directive {
        std::size_t file;
        std::string name; // header name with delimiters, or a macro
        bool next;
    };
    std::vector<Directive> directives;
    std::vector<bool> computed(files_.size(), false);

    // Pass 1: directives and macro definitions, line by line.
    for (std::size_t f = 0; f < files_.size(); ++f) {
        std::string_view text = files_[f].text;
        std::size_t start = 0;
        while (start < text.size()) {
            auto end = text.find('\n', start);
            if (end == std::string_view::npos) {
                end = text.size();
            }
            auto line = text.substr(start, end - start);
            start = end + 1;

            std::size_t i = 0;
            skip_spaces(line, i);
            if (line.substr(i, 1) == "#") {
                ++i;
            } else if (line.substr(i, 2) == "%:") {
                i += 2;
            } else {
                continue;
            }
            skip_spaces(line, i);
            auto keyword = identifier_at(line, i);
            skip_spaces(line, i);
            if (keyword == "include" || keyword == "include_next" ||
                keyword == "import" || keyword == "embed") {
                const bool next = keyword == "include_next";
                if (auto name = header_name_at(line, i); !name.empty()) {
                    directives.push_back({f, std::move(name), next});
                } else if (auto macro = identifier_at(line, i);
                           !macro.empty()) {
                    skip_spaces(line, i);
                    // A macro name alone may be resolved below; anything
                    // else (a function-like macro) is computed.
                    if (i == line.size()) {
                        directives.push_back({f, std::string(macro), next});
                    } else {
                        computed[f] = true;
                    }
                } else if (i < line.size() && keyword != "import") {
                    computed[f] = true;
                }
            } else if (keyword == "define") {
                auto name = identifier_at(line, i);
                if (name.empty()) {
                    continue;
                }
                if (i < line.size() && line[i] == '(') {
                    // Function-like: an alias when its body passes one of
                    // its parameters to a query.
                    auto close = line.find(')', i);
                    if (close == std::string_view::npos) {
                        continue;
                    }
                    std::set<std::string, std::less<>> parameters;
                    for (std::size_t p = i + 1; p < close;) {
                        auto id = identifier_at(line, p);
                        if (id.empty()) {
                            ++p;
                        } else {
                            parameters.emplace(id);
                        }
                    }
                    auto body = line.substr(close + 1);
                    for (std::size_t b = 0; b < body.size();) {
                        auto id = identifier_at(body, b);
                        if (id.empty()) {
                            ++b;
                            continue;
                        }
                        if (!lookup_query(id)) {
                            continue;
                        }
                        auto a = b;
                        skip_spaces(body, a);
                        if (a < body.size() && body[a] == '(') {
                            ++a;
                            skip_spaces(body, a);
                            auto argument = identifier_at(body, a);
                            if (parameters.contains(argument) &&
                                !lookup_query(name)) {
                                aliases.emplace(name);
                            }
                        }
                    }
                } else {
                    skip_spaces(line, i);
                    auto value = header_name_at(line, i);
                    if (value.empty()) {
                        auto id = identifier_at(line, i);
                        value = std::string(id);
                    }
                    skip_spaces(line, i);
                    if (!value.empty() && i == line.size()) {
                        definitions[std::string(name)].push_back(value);
                    }
                }
            }
        }
    }

    // Header names a macro can stand for; false if some definition is not
    // literal (or none is known).
    auto expand = [&](const std::string &macro, Strings &out) {
        std::vector<std::pair<std::string, int>> pending{{macro, 0}};
        std::set<std::string> visited;
        while (!pending.empty()) {
            auto [name, depth] = pending.back();
            pending.pop_back();
            if (!visited.insert(name).second) {
                continue;
            }
            auto found = definitions.find(name);
            if (found == definitions.end() || depth >= kMaxMacroDepth) {
                return false;
            }
            for (const auto &value : found->second) {
                if (value.starts_with('<') || value.starts_with('"')) {
                    out.push_back(value);
                } else {
                    pending.emplace_back(value, depth + 1);
                }
            }
        }
        return true;
    };

    struct Lookup {
        std::size_t file;
        std::string name;
        bool next;
    };
    std::vector<Lookup> lookups;
    for (auto &d : directives) {
        if (d.name.starts_with('<') || d.name.starts_with('"')) {
            lookups.push_back({d.file, std::move(d.name), d.next});
            continue;
        }
        Strings names;
        if (!expand(d.name, names)) {
            computed[d.file] = true;
        }
        for (auto &n : names) {
            lookups.push_back({d.file, std::move(n), d.next});
        }
    }

    // Pass 2: queries (the alias set is complete only now).
    for (std::size_t f = 0; f < files_.size() && fallback_.empty(); ++f) {
        std::string_view text = files_[f].text;
        // Parameters of the function-like #define on the current line.
        std::set<std::string, std::less<>> parameters;
        std::size_t line_end = 0;
        for (std::size_t i = 0; i < text.size();) {
            if (i >= line_end) {
                parameters.clear();
                line_end = text.find('\n', i);
                if (line_end == std::string_view::npos) {
                    line_end = text.size();
                }
                auto line = text.substr(i, line_end - i);
                std::size_t p = 0;
                skip_spaces(line, p);
                if (line.substr(p, 1) == "#" || line.substr(p, 2) == "%:") {
                    p += line[p] == '#' ? 1 : 2;
                    skip_spaces(line, p);
                    if (identifier_at(line, p) == "define") {
                        skip_spaces(line, p);
                        identifier_at(line, p);
                        if (p < line.size() && line[p] == '(') {
                            for (++p; p < line.size() && line[p] != ')';) {
                                auto id = identifier_at(line, p);
                                if (id.empty()) {
                                    ++p;
                                } else {
                                    parameters.emplace(id);
                                }
                            }
                        }
                    }
                }
            }
            if (text[i] == '"' || (text[i] == '\'' &&
                                   (i == 0 || !identifier_part(text[i - 1])))) {
                // Skip literals: a query spelled in a string is no query.
                const char q = text[i];
                for (++i; i < text.size() && text[i] != q && text[i] != '\n';
                     ++i) {
                    if (text[i] == '\\') {
                        ++i;
                    }
                }
                ++i;
                continue;
            }
            if (!identifier_part(text[i])) {
                ++i;
                continue;
            }
            if (!identifier_start(text[i])) {
                while (i < text.size() && identifier_part(text[i])) {
                    ++i; // a number (or the rest of one)
                }
                continue;
            }
            auto id = identifier_at(text, i);
            if (!lookup_query(id) && !aliases.contains(id)) {
                continue;
            }
            auto a = i;
            skip_spaces(text, a);
            if (a >= text.size() || text[a] != '(') {
                continue; // defined(__has_include), #ifdef __has_include
            }
            ++a;
            skip_spaces(text, a);
            const bool next = id.ends_with("_next");
            if (auto name = header_name_at(text, a); !name.empty()) {
                lookups.push_back({f, std::move(name), next});
                continue;
            }
            auto argument = identifier_at(text, a);
            skip_spaces(text, a);
            if (!argument.empty() && parameters.contains(argument)) {
                continue; // the definition of an alias
            }
            Strings names;
            if (argument.empty() || a >= text.size() || text[a] != ')' ||
                !expand(std::string(argument), names)) {
                fallback_ = "include query without a literal header name (" +
                            std::string(id) + ") in " + files_[f].path;
                break;
            }
            for (auto &n : names) {
                lookups.push_back({f, std::move(n), next});
            }
        }
    }

    // Probing: each candidate is examined once.
    std::unordered_map<std::string, PathState> states;
    auto state_of = [&](const std::string &path) {
        auto [it, inserted] = states.try_emplace(path, PathState::Absent);
        if (inserted) {
            if (states.size() > kMaxProbes) {
                throw Error("include lookups exceed " +
                            std::to_string(kMaxProbes) + " candidates");
            }
            it->second = path_state(path);
        }
        return it->second;
    };
    // A candidate below a search directory is examined component by
    // component: below a missing component (or a file) nothing can be
    // found, and that one record covers every candidate beneath it.
    // Only the components examined are recorded.
    auto probe = [&](const std::string &directory,
                     const std::string &candidate) {
        if (!directory.empty() && candidate.size() > directory.size() + 1) {
            auto base = directory.ends_with('/') ? directory.size() - 1
                                                 : directory.size();
            for (auto slash = candidate.find('/', base + 1);
                 slash != std::string::npos;
                 slash = candidate.find('/', slash + 1)) {
                if (state_of(candidate.substr(0, slash)) !=
                    PathState::Directory) {
                    return PathState::Absent;
                }
            }
        }
        return state_of(candidate);
    };
    // Found files, as normal paths: the dependencies a lookup explains.
    std::unordered_set<std::string> explained;
    // Found candidates with the search directory they were found below.
    std::vector<std::pair<std::string, std::string>> found;

    auto resolve = [&](const std::string &from, std::string_view spelling,
                       bool quoted, bool next, bool gch) {
        auto visit = [&](const std::string &directory) {
            auto candidate = directory.empty() ? std::string(spelling)
                                               : join(directory, spelling);
            if (gch) {
                probe(directory, candidate + ".gch");
            }
            if (probe(directory, candidate) != PathState::File) {
                return false;
            }
            explained.insert(normal(candidate));
            found.emplace_back(candidate, directory);
            return !next;
        };
        if (spelling.starts_with('/')) {
            visit({});
            return;
        }
        if (quoted && !from.empty() && visit(from)) {
            return;
        }
        for (std::size_t k = 0; k < search_.size(); ++k) {
            // Nothing is found below a missing search directory: its own
            // (absent) record covers every candidate there.
            if (search_states_[k] == PathState::Directory &&
                visit(search_[k])) {
                return;
            }
        }
    };

    // -include and implicit preincludes: searched from the compiler's
    // working directory (private to the launcher), then as quoted.
    for (const auto &name : forced_) {
        auto spelling = std::string_view(name).substr(1, name.size() - 2);
        if (!spelling.empty()) {
            resolve({}, spelling, name.starts_with('"'), false, gcc_);
        }
    }
    for (const auto &l : lookups) {
        const bool quoted = l.name.starts_with('"');
        auto spelling = std::string_view(l.name).substr(1, l.name.size() - 2);
        if (spelling.empty()) {
            continue;
        }
        const auto &file = files_[l.file];
        resolve(fs::path(file.path).parent_path().string(), spelling, quoted,
                l.next, gcc_ && file.primary);
    }

    // Dependencies no literal lookup explains (preincludes, -include,
    // computed includes): the candidates of every spelling they have below
    // a search directory, in the directories before it and in the
    // directory of each file with a computed include. With a computed
    // include, a dependency could also have been reached under another
    // spelling than the one a literal lookup explains: all count.
    const bool any_computed =
        std::ranges::find(computed, true) != computed.end();
    Strings computed_from;
    for (std::size_t f = 0; f < files_.size(); ++f) {
        if (computed[f]) {
            computed_from.push_back(
                fs::path(files_[f].path).parent_path().string());
        }
    }
    for (const auto &file : files_) {
        if (!any_computed && (file.primary || explained.contains(file.path))) {
            continue;
        }
        for (std::size_t k = 0; k < search_.size(); ++k) {
            auto spelling = relative_below(file.path, search_[k]);
            if (spelling.empty()) {
                continue;
            }
            for (std::size_t j = 0; j < k; ++j) {
                if (search_states_[j] != PathState::Directory) {
                    continue;
                }
                auto candidate = join(search_[j], spelling);
                if (probe(search_[j], candidate) == PathState::File) {
                    found.emplace_back(candidate, search_[j]);
                }
            }
            for (const auto &from : computed_from) {
                auto candidate = join(from, spelling);
                if (probe(from, candidate) == PathState::File) {
                    found.emplace_back(candidate, from);
                }
            }
        }
    }

    // A found candidate stamped after the window opened (or reached
    // through a directory or symlink created then) may not be the state
    // the compilation saw.
    if (!window.clock_stable()) {
        throw Error("wall clock changed or was unavailable");
    }
    for (const auto &[candidate, directory] : found) {
        if (window.touched(file_stat(candidate))) {
            throw Error("include candidate changed during compilation: " +
                        candidate);
        }
        auto rest = directory.empty()
                        ? std::string_view{}
                        : std::string_view(candidate).substr(
                              std::min(candidate.size(), directory.size() + 1));
        for (auto slash = rest.find('/'); slash != std::string_view::npos;
             slash = rest.find('/', slash + 1)) {
            auto ancestor = join(directory, rest.substr(0, slash));
            struct stat s{};
            if (::lstat(ancestor.c_str(), &s) == 0 &&
                window.touched(to_file_stat(s))) {
                throw Error("include candidate changed during compilation: " +
                            ancestor);
            }
        }
    }

    observe_search(manifest);
    const auto excluded =
        excluded_.empty() ? std::string() : normal(excluded_.string());
    for (const auto &[path, state] : states) {
        // Candidates are spelled below normal directories: a prefix test
        // suffices unless the spelling climbs ("..").
        const bool inside =
            !excluded.empty() &&
            (path.find("/..") != std::string::npos
                 ? within(path, excluded)
                 : path == excluded || path.starts_with(excluded + "/"));
        if (!inside) {
            manifest.add_probe({path, state});
        }
    }
    probes_ = states.size();

    if (!fallback_.empty()) {
        manifest.add_directories(search_, excluded_);
    }
}
} // namespace cxx
