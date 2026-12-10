#include "ast_prefix.hpp"
#include <algorithm>
#include <chrono>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace cxx::ast {

std::string canonical_path(const std::string &path) {
    std::error_code ec;
    auto p = fs::weakly_canonical(cxx::absolute(path), ec);
    return ec ? cxx::absolute(path).lexically_normal().string() : p.string();
}

namespace {

bool identifier_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    while (!s.empty() &&
           (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

// "#include <x>" or "#include "x"" alone on the line (a comment may
// follow); empty otherwise.
std::string plain_include(std::string_view line) {
    line = trim(line);
    if (!line.starts_with('#')) {
        return {};
    }
    line = trim(line.substr(1));
    if (!line.starts_with("include") || line.starts_with("include_next")) {
        return {};
    }
    line = trim(line.substr(7));
    if (line.empty() || (line.front() != '<' && line.front() != '"')) {
        return {};
    }
    const char close = line.front() == '<' ? '>' : '"';
    auto end = line.find(close, 1);
    if (end == std::string_view::npos || end == 1) {
        return {};
    }
    auto spelled = line.substr(0, end + 1);
    auto rest = trim(line.substr(end + 1));
    if (!rest.empty() && !rest.starts_with("//") && !rest.starts_with("/*")) {
        return {};
    }
    return "#include " + std::string(spelled);
}

// Brace depth of the active code, literals and directives excepted.
class Braces {
  public:
    void line(std::string_view s) {
        std::size_t i = 0;
        if (raw_.empty()) {
            auto t = trim(s);
            if (t.starts_with('#')) {
                return; // directives, -dD macro definitions included
            }
        }
        while (i < s.size()) {
            if (!raw_.empty()) {
                auto end = s.find(raw_, i);
                if (end == std::string_view::npos) {
                    return;
                }
                i = end + raw_.size();
                raw_.clear();
                continue;
            }
            const char c = s[i];
            if (c == '/' && i + 1 < s.size() && s[i + 1] == '/') {
                return;
            }
            if (c == '"') {
                auto prefix = token_before(s, i);
                if (!prefix.empty() && prefix.back() == 'R' &&
                    (prefix == "R" || prefix == "LR" || prefix == "uR" ||
                     prefix == "UR" || prefix == "u8R")) {
                    auto open = s.find('(', i + 1);
                    if (open == std::string_view::npos) {
                        broken_ = true;
                        return;
                    }
                    raw_ =
                        ")" + std::string(s.substr(i + 1, open - i - 1)) + "\"";
                    i = open + 1;
                    continue;
                }
                i = skip_quoted(s, i, '"');
                continue;
            }
            if (c == '\'') {
                auto prefix = token_before(s, i);
                if (!prefix.empty() &&
                    ((prefix.front() >= '0' && prefix.front() <= '9') ||
                     prefix.front() == '.')) {
                    ++i; // digit separator
                    continue;
                }
                i = skip_quoted(s, i, '\'');
                continue;
            }
            if (c == '{') {
                ++depth_;
            } else if (c == '}') {
                if (--depth_ < 0) {
                    broken_ = true;
                }
            }
            ++i;
        }
    }

    long depth() const { return depth_; }
    bool broken() const { return broken_; }

  private:
    long depth_ = 0;
    bool broken_ = false;
    std::string raw_; // the end of the raw string being read

    static std::string_view token_before(std::string_view s, std::size_t i) {
        std::size_t b = i;
        while (b > 0 && (identifier_char(s[b - 1]) || s[b - 1] == '.' ||
                         s[b - 1] == '\'')) {
            --b;
        }
        return s.substr(b, i - b);
    }

    std::size_t skip_quoted(std::string_view s, std::size_t i, char quote) {
        for (++i; i < s.size(); ++i) {
            if (s[i] == '\\') {
                ++i;
            } else if (s[i] == quote) {
                return i + 1;
            }
        }
        broken_ = true; // a literal does not span lines here
        return s.size();
    }
};

bool allowed_pragma(std::string_view text) {
    text = trim(text.substr(text.find("pragma") + 6));
    // Diagnostics and bookkeeping; push/pop_macro act on macros, whose
    // effects the token comparison sees.
    for (std::string_view ok :
         {"GCC diagnostic", "clang diagnostic", "GCC system_header",
          "clang system_header", "once", "region", "endregion", "message",
          "GCC warning", "clang deprecated", "push_macro", "pop_macro"}) {
        if (text.starts_with(ok)) {
            return true;
        }
    }
    return false;
}

constexpr std::int32_t kContext = -1; // the package's code, re-read headers
constexpr std::int32_t kFixed = -2;   // prelude, forced includes

struct Frame {
    std::string file; // canonical, or "<built-in>" etc.
    std::uint32_t id = 0;
    bool pseudo = false, owned = false, unit = false, fixed = false;
    int candidate = -1;
    bool root = false; // the candidate's own header
};

struct Marker {
    long line = 0;
    std::string file;
    bool enter = false, leave = false;
};

std::optional<Marker> marker(std::string_view s) {
    if (s.size() < 4 || s[0] != '#' || s[1] != ' ' || s[2] < '0' ||
        s[2] > '9') {
        return std::nullopt;
    }
    Marker m;
    std::size_t i = 2;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        m.line = m.line * 10 + (s[i] - '0');
        ++i;
    }
    if (i + 1 >= s.size() || s[i] != ' ' || s[i + 1] != '"') {
        return std::nullopt;
    }
    for (i += 2; i < s.size() && s[i] != '"'; ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            ++i;
        }
        m.file.push_back(s[i]);
    }
    for (++i; i < s.size(); ++i) {
        if (s[i] == '1' && (i + 1 == s.size() || s[i + 1] == ' ')) {
            m.enter = true;
        } else if (s[i] == '2' && (i + 1 == s.size() || s[i + 1] == ' ')) {
            m.leave = true;
        }
    }
    return m;
}

// Token lines of a preprocessed unit, by file: the frames of the markers.
class Lines {
  public:
    explicit Lines(std::string unit) : unit_(std::move(unit)) {
        out.files.emplace_back("<unit>");
    }

    TokenLines out;

    // The file a marker names: canonical; 0 for the unit.
    std::uint32_t id(const std::string &canonical) {
        if (canonical == unit_) {
            return 0;
        }
        auto [it, inserted] = ids_.try_emplace(
            canonical, static_cast<std::uint32_t>(out.files.size()));
        if (inserted) {
            out.files.push_back(canonical);
        }
        return it->second;
    }

    void add(std::string_view text, std::uint32_t file, std::int32_t origin) {
        text = trim(text);
        if (text.empty()) {
            return;
        }
        out.begin.push_back(out.text.size());
        out.text.append(text);
        out.text.push_back('\n');
        out.file.push_back(file);
        out.origin.push_back(origin);
    }

  private:
    std::string unit_;
    std::unordered_map<std::string, std::uint32_t> ids_;
};

class Analyzer {
  public:
    explicit Analyzer(const PrefixRequest &request)
        : request_(request), lines_(canonical_path(request.source.string())) {
        unit_ = canonical_path(request.source.string());
        for (const auto &r : request.roots) {
            roots_.push_back(canonical_path(r));
        }
    }

    void line(std::string_view s) {
        if (failed()) {
            return;
        }
        if (auto m = marker(s)) {
            on_marker(*m);
            return;
        }
        braces_.line(s);
        if (stack_.empty()) {
            return;
        }
        const auto &top = stack_.back();
        std::int32_t origin = kContext;
        if (top.unit || top.fixed || top.pseudo) {
            origin = kFixed;
        } else if (top.candidate >= 0) {
            origin = top.candidate;
        }
        lines_.add(s, top.id, origin);
        auto t = trim(s);
        if (top.owned && t.starts_with('#') && barrier_ == npos) {
            t = trim(t.substr(1));
            if (t.starts_with("pragma") && !allowed_pragma(t)) {
                barrier_ = out_.candidates.size();
                barrier_reason_ = "#" + std::string(t) + " in " + top.file;
            }
        }
    }

    PrefixAnalysis finish() {
        out_.entered.insert(seen_.begin(), seen_.end());
        if (out_.unsafe.empty() && braces_.broken()) {
            out_.unsafe = "the preprocessed unit has unbalanced braces or "
                          "literals the analysis cannot follow";
        }
        if (!out_.unsafe.empty()) {
            out_.candidates.clear();
            return std::move(out_);
        }
        for (std::size_t i = 0; i < out_.candidates.size(); ++i) {
            auto &c = out_.candidates[i];
            if (!c.blocker.empty()) {
                continue;
            }
            if (i >= barrier_) {
                c.blocker = "after " + barrier_reason_;
                continue;
            }
            c.directive = directive(c.includer, c.line);
            if (c.directive.empty()) {
                c.blocker = "the directive at " + c.includer + ":" +
                            std::to_string(c.line) + " is not a plain #include";
            }
        }
        out_.tokens = std::move(lines_.out);
        const auto &origin = out_.tokens.origin;
        out_.header_start = static_cast<std::size_t>(
            std::ranges::find_if(origin, [](auto o) { return o != kFixed; }) -
            origin.begin());
        return std::move(out_);
    }

    bool failed() const { return !out_.unsafe.empty(); }

  private:
    static constexpr std::size_t npos = static_cast<std::size_t>(-1);
    const PrefixRequest &request_;
    Lines lines_;
    std::string unit_;
    Strings roots_;
    std::vector<Frame> stack_;
    std::unordered_set<std::string> seen_;
    std::unordered_map<std::string, bool> owned_cache_;
    std::size_t barrier_ = npos;
    std::string barrier_reason_;
    Braces braces_;
    PrefixAnalysis out_;
    std::unordered_map<std::string, std::vector<std::string>> sources_;

    bool owned(const std::string &file) {
        auto [it, inserted] = owned_cache_.try_emplace(file, false);
        if (inserted) {
            it->second = std::ranges::any_of(roots_, [&](const auto &r) {
                return within(fs::path(file), r);
            });
        }
        return it->second;
    }

    void on_marker(const Marker &m) {
        const bool pseudo = m.file.starts_with('<');
        const auto file = pseudo ? m.file : canonical_path(m.file);
        if (stack_.empty()) {
            Frame f{file, 0, pseudo, false, file == unit_};
            stack_.push_back(f);
            return;
        }
        if (m.enter) {
            enter(file, pseudo);
        } else if (m.leave) {
            leave(file, m.line);
        }
    }

    void enter(const std::string &file, bool pseudo) {
        const Frame parent = stack_.back();
        Frame f{file};
        f.pseudo = pseudo;
        if (pseudo) {
            stack_.push_back(f);
            return;
        }
        f.id = lines_.id(file);
        f.owned = owned(file);
        const bool first = seen_.insert(file).second;
        const bool context = parent.owned || parent.unit;
        if (f.owned) {
            if (first) {
                out_.owned_files.push_back(file);
            }
            if (parent.fixed || parent.pseudo) {
                out_.unsafe = "the package's header " + file +
                              " is read by the prelude or a forced include";
            } else if (parent.candidate >= 0) {
                block(parent.candidate,
                      "it reads the package's header " + file);
            }
            stack_.push_back(f);
            return;
        }
        if (parent.pseudo || parent.fixed) {
            f.fixed = true;
            if (first) {
                out_.fixed_files.push_back(file);
            }
        } else if (parent.candidate >= 0) {
            f.candidate = parent.candidate;
            if (first) {
                out_.candidates[f.candidate].files.push_back(file);
            }
        } else if (context && first) {
            PrefixCandidate c;
            c.file = file;
            c.includer = parent.file;
            c.files.push_back(file);
            c.first_line = lines_.out.size();
            if (braces_.depth() != 0) {
                c.blocker = "included inside braces (a namespace, class or "
                            "extern \"C\" block)";
            }
            f.candidate = static_cast<int>(out_.candidates.size());
            f.root = true;
            out_.candidates.push_back(std::move(c));
        }
        // Otherwise: an external header read again (no include guard), or
        // first read under such a re-read: the package's context, which
        // stays in the dump.
        stack_.push_back(f);
    }

    void leave(const std::string &file, long line) {
        while (stack_.size() > 1 && stack_.back().file != file) {
            const Frame child = stack_.back();
            stack_.pop_back();
            if (stack_.back().file != file) {
                continue;
            }
            const auto &parent = stack_.back();
            // The directive is on the line before the one resumed.
            if (parent.unit &&
                line - 1 <= static_cast<long>(request_.prelude_lines)) {
                if (child.owned) {
                    out_.unsafe = "the prelude includes the package's "
                                  "header " +
                                  child.file;
                } else if (child.root) {
                    // A prelude include: precompiled with the prelude.
                    auto &c = out_.candidates[child.candidate];
                    if (!c.blocker.empty()) {
                        out_.unsafe =
                            "the prelude's " + c.file + ": " + c.blocker;
                        return;
                    }
                    for (auto &f : c.files) {
                        out_.fixed_files.push_back(f);
                    }
                    c.blocker = "prelude";
                    auto &origin = lines_.out.origin;
                    for (auto i = c.first_line; i < origin.size(); ++i) {
                        if (origin[i] == child.candidate) {
                            origin[i] = kFixed;
                        }
                    }
                }
            } else if (child.root) {
                out_.candidates[child.candidate].line = line - 1;
            }
        }
    }

    void block(int candidate, const std::string &why) {
        auto &c = out_.candidates[candidate];
        if (c.blocker.empty()) {
            c.blocker = why;
        }
    }

    std::string directive(const std::string &includer, long line) {
        auto it = sources_.find(includer);
        if (it == sources_.end()) {
            std::vector<std::string> v;
            try {
                std::istringstream in(read_file(includer));
                for (std::string l; std::getline(in, l);) {
                    v.push_back(std::move(l));
                }
            } catch (const std::exception &) {
            }
            it = sources_.emplace(includer, std::move(v)).first;
        }
        if (line < 1 || static_cast<std::size_t>(line) > it->second.size()) {
            return {};
        }
        return plain_include(it->second[line - 1]);
    }
};

// Identifiers of a file's text (empty if it cannot be read).
std::unordered_set<std::string> identifiers(const std::string &file) {
    std::unordered_set<std::string> out;
    std::string text;
    try {
        text = read_file(file);
    } catch (const std::exception &) {
        return out;
    }
    for (std::size_t i = 0; i < text.size();) {
        if (!identifier_char(text[i]) || (text[i] >= '0' && text[i] <= '9')) {
            ++i;
            continue;
        }
        std::size_t n = i;
        while (n < text.size() && identifier_char(text[n])) {
            ++n;
        }
        out.emplace(text, i, n - i);
        i = n;
    }
    return out;
}

// Whether a file #defines or #undefs one of `names`.
bool defines_any(const std::string &file,
                 const std::unordered_set<std::string> &names) {
    std::string text;
    try {
        text = read_file(file);
    } catch (const std::exception &) {
        return true; // unknown: a suspect
    }
    std::istringstream in(text);
    for (std::string l; std::getline(in, l);) {
        auto t = trim(l);
        if (!t.starts_with('#')) {
            continue;
        }
        t = trim(t.substr(1));
        std::size_t skip = t.starts_with("define")  ? 6
                           : t.starts_with("undef") ? 5
                                                    : 0;
        if (skip == 0) {
            continue;
        }
        t = trim(t.substr(skip));
        std::size_t n = 0;
        while (n < t.size() && identifier_char(t[n])) {
            ++n;
        }
        if (n > 0 && names.contains(std::string(t.substr(0, n)))) {
            return true;
        }
    }
    return false;
}

// Feeds a process's stdout to `line`, one line at a time.
Result preprocess(const PrefixRequest &request, const fs::path &source,
                  const std::function<void(std::string_view)> &line) {
    std::string pending;
    ProcessSpec spec;
    spec.args = request.command;
    append(spec.args, {"-E", source.string()});
    spec.scratch = request.scratch;
    spec.merge_output = false;
    spec.stdout_sink = [&](std::string_view data) {
        pending.append(data);
        std::size_t begin = 0;
        for (std::size_t nl;
             (nl = pending.find('\n', begin)) != std::string::npos;
             begin = nl + 1) {
            line(std::string_view(pending).substr(begin, nl - begin));
        }
        pending.erase(0, begin);
    };
    auto result = process(spec);
    if (!pending.empty()) {
        line(pending);
    }
    return result;
}

double since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now() - start)
        .count();
}

} // namespace

std::string_view TokenLines::line(std::size_t i) const {
    auto end = i + 1 < begin.size() ? begin[i + 1] : text.size();
    return std::string_view(text).substr(begin[i], end - begin[i] - 1);
}

PrefixAnalysis analyze_prefix(const PrefixRequest &request) {
    const auto start = std::chrono::steady_clock::now();
    Analyzer analyzer(request);
    auto result = preprocess(request, request.source,
                             [&](std::string_view l) { analyzer.line(l); });
    auto out = analyzer.finish();
    if (result.code != 0 && out.unsafe.empty()) {
        out.unsafe = "the unit does not preprocess";
        out.candidates.clear();
    }
    out.milliseconds = since(start);
    return out;
}

PrefixPlan plan_prefix(const PrefixAnalysis &analysis,
                       const std::set<std::string> &keep_out,
                       const std::set<std::size_t> &pinned) {
    PrefixPlan plan;
    plan.files.insert(analysis.fixed_files.begin(), analysis.fixed_files.end());
    for (std::size_t i = 0; i < analysis.candidates.size(); ++i) {
        const auto &c = analysis.candidates[i];
        if (c.blocker == "prelude") {
            continue;
        }
        if (pinned.contains(i)) {
            plan.skipped.push_back(c.file + ": preprocessing differs when it "
                                            "moves before the package's code");
            continue;
        }
        // A header that cannot move stays where it is; the ones after it
        // may still move (check_reorder decides).
        if (!c.blocker.empty()) {
            plan.skipped.push_back(c.file + ": " + c.blocker);
            continue;
        }
        auto kept = std::ranges::find_if(
            c.files, [&](const auto &f) { return keep_out.contains(f); });
        if (kept != c.files.end()) {
            plan.skipped.push_back(c.file + ": it reads " + *kept +
                                   ", which declares a re-exported "
                                   "dependency name");
            continue;
        }
        plan.directives.push_back(c.directive);
        plan.indices.push_back(i);
        plan.files.insert(c.files.begin(), c.files.end());
        ++plan.used;
    }
    return plan;
}

std::set<std::string> files_naming(const PrefixAnalysis &analysis,
                                   const std::set<std::string> &names) {
    std::set<std::string> out;
    for (const auto &c : analysis.candidates) {
        for (const auto &f : c.files) {
            const auto ids = identifiers(f);
            if (std::ranges::any_of(
                    names, [&](const auto &n) { return ids.contains(n); })) {
                out.insert(f);
            }
        }
    }
    return out;
}

ReorderCheck check_reorder(const PrefixRequest &request,
                           const PrefixAnalysis &analysis,
                           const PrefixPlan &plan) {
    const auto start = std::chrono::steady_clock::now();
    ReorderCheck check;
    const auto &o = analysis.tokens;
    // The unit as the PCH reads it: prelude, prefix, headers.
    std::string text;
    {
        std::istringstream in(read_file(request.source));
        std::size_t n = 0;
        bool placed = false;
        for (std::string l; std::getline(in, l); ++n) {
            if (n == request.prelude_lines && !placed) {
                for (const auto &d : plan.directives) {
                    text += d + "\n";
                }
                placed = true;
            }
            text += l + "\n";
        }
        if (!placed) {
            for (const auto &d : plan.directives) {
                text += d + "\n";
            }
        }
    }
    const auto reordered = request.source.parent_path() / "reordered.cpp";
    atomic_write(reordered, text);

    // The expected order: the prelude's lines, the prefix's, the rest.
    std::vector<std::size_t> expected;
    expected.reserve(o.size());
    std::vector<bool> moved(analysis.candidates.size(), false);
    for (auto i : plan.indices) {
        moved[i] = true;
    }
    auto is_moved = [&](std::size_t i) {
        return o.origin[i] >= 0 && moved[static_cast<std::size_t>(o.origin[i])];
    };
    for (std::size_t i = 0; i < analysis.header_start; ++i) {
        expected.push_back(i);
    }
    for (std::size_t i = analysis.header_start; i < o.size(); ++i) {
        if (is_moved(i)) {
            expected.push_back(i);
        }
    }
    for (std::size_t i = analysis.header_start; i < o.size(); ++i) {
        if (!is_moved(i)) {
            expected.push_back(i);
        }
    }

    // Compared while the preprocessor writes.
    const auto unit = canonical_path(reordered.string());
    std::vector<std::string> stack;
    std::size_t at = 0;
    bool differs = false;
    std::string actual_file, actual_text;
    auto result = preprocess(request, reordered, [&](std::string_view s) {
        if (differs) {
            return;
        }
        if (auto m = marker(s)) {
            const auto file =
                m->file.starts_with('<') ? m->file : canonical_path(m->file);
            const auto label = file == unit ? std::string("<unit>") : file;
            if (stack.empty() || m->enter) {
                stack.push_back(label);
            } else if (m->leave) {
                while (stack.size() > 1 && stack.back() != label) {
                    stack.pop_back();
                }
            }
            return;
        }
        auto t = trim(s);
        if (t.empty() || stack.empty()) {
            return;
        }
        if (at >= expected.size() ||
            o.files[o.file[expected[at]]] != stack.back() ||
            o.line(expected[at]) != t) {
            differs = true;
            actual_file = stack.back();
            actual_text = std::string(t);
            return;
        }
        ++at;
    });
    check.milliseconds = since(start);
    if (result.code != 0) {
        check.difference = "the reordered unit does not preprocess";
        check.after = plan.indices;
        return check;
    }
    if (!differs && at == expected.size()) {
        check.equivalent = true;
        return check;
    }
    auto shorten = [](std::string_view v) {
        return std::string(v.substr(0, 80)) + (v.size() > 80 ? "..." : "");
    };
    if (at >= expected.size()) {
        check.difference =
            "extra line from " + actual_file + ": " + shorten(actual_text);
        check.line = o.size();
        return check;
    }
    const auto line = expected[at];
    check.difference =
        o.files[o.file[line]] + ": \"" + shorten(o.line(line)) + "\" became " +
        (differs ? actual_file + ": \"" + shorten(actual_text) + "\""
                 : std::string("the end"));
    if (o.origin[line] >= 0 &&
        moved[static_cast<std::size_t>(o.origin[line])]) {
        check.candidate = static_cast<std::size_t>(o.origin[line]);
        return check;
    }
    check.line = line;
    for (auto i : plan.indices) {
        if (analysis.candidates[i].first_line > line ||
            line < analysis.header_start) {
            check.after.push_back(i);
        }
    }
    // What the package's code reads differently is a macro: a header moved
    // before it defines one that file names.
    const auto &where = o.files[o.file[line]];
    const auto names =
        identifiers(where == "<unit>" ? request.source.string() : where);
    for (auto i : check.after) {
        const auto &files = analysis.candidates[i].files;
        if (std::ranges::any_of(
                files, [&](const auto &f) { return defines_any(f, names); })) {
            check.suspects.push_back(i);
        }
    }
    return check;
}

} // namespace cxx::ast
