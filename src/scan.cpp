#include "scan.hpp"
#include "default_pch.hpp"
#include "internal.hpp"
#include "json.hpp"
#include <algorithm>
#include <array>
#include <map>
#include <sstream>
#include <unordered_set>

namespace cxx {
namespace {
constexpr std::string_view kScanFormat = "scan-1";

std::string byte(auto value) {
    return std::string(1, static_cast<char>(value));
}

template <typename Enum> Enum enum_from(std::string_view field, Enum last) {
    if (field.size() != 1 ||
        static_cast<std::uint8_t>(field[0]) > static_cast<std::uint8_t>(last)) {
        throw Error("invalid scan record");
    }
    return static_cast<Enum>(field[0]);
}

std::string pack_module(const ModuleReference &m) {
    return pack({m.name, byte(m.kind), m.interface ? "1" : "0", m.source_path,
                 m.lookup, byte(m.evidence)});
}

ModuleReference unpack_module(std::string_view data) {
    auto f = unpack(data);
    if (f.size() != 6) {
        throw Error("invalid scan record");
    }
    return {f[0], enum_from(f[1], ModuleKind::HeaderUnit), f[2] == "1", f[3],
            f[4], enum_from(f[5], Evidence::Inferred)};
}

std::string version_of(std::string_view version_output) {
    // "clang version 23.1.2 (...)", "Ubuntu LLVM version 18.1.3"
    auto at = version_output.find("version ");
    if (at == std::string_view::npos) {
        return {};
    }
    auto rest = version_output.substr(at + 8);
    auto end = rest.find_first_not_of("0123456789.");
    return std::string(rest.substr(0, end));
}

std::string major_minor(const std::string &version) {
    auto first = version.find('.');
    if (first == std::string::npos) {
        return version;
    }
    auto second = version.find('.', first + 1);
    return version.substr(0, second);
}

bool is_interface_unit(std::string_view text) {
    std::istringstream lines{std::string(text)};
    std::string line;
    while (std::getline(lines, line)) {
        auto t = trim(line);
        if (t.starts_with("export module ") ||
            t.starts_with("export module\t")) {
            return true;
        }
    }
    return false;
}

// A unit with a module declaration ("module;", "module m;", "export
// module m;"): nothing may be injected before it.
bool is_module_unit(std::string_view text) {
    std::istringstream lines{std::string(text)};
    std::string line;
    while (std::getline(lines, line)) {
        auto t = trim(line);
        if (t.starts_with("export ")) {
            t = trim(t.substr(7));
        }
        if (t.starts_with("module") &&
            (t.size() == 6 ||
             std::string_view(" \t;").find(t[6]) != std::string_view::npos)) {
            return true;
        }
    }
    return false;
}

// A dependency scanner's run, counted apart from other subprocesses.
Result scanner_process(const ProcessSpec &spec) {
    metrics::count(metrics::Counter::ScannerProcesses);
    metrics::Scope timed(metrics::Timer::ScannerProcesses);
    return process(spec);
}

std::string failure_text(const Result &r) {
    auto text = r.output + r.stderr_output;
    return trim(text.size() > 4000 ? text.substr(0, 4000) + "..." : text);
}
} // namespace

std::string ModuleReference::primary() const {
    auto colon = name.find(':');
    return colon == std::string::npos ? name : name.substr(0, colon);
}

std::string_view status_name(ScanStatus status) {
    switch (status) {
    case ScanStatus::Complete:
        return "complete";
    case ScanStatus::Partial:
        return "partial";
    case ScanStatus::Inconclusive:
        return "inconclusive";
    case ScanStatus::Unsupported:
        return "unsupported";
    case ScanStatus::Invalid:
        return "invalid";
    }
    return "invalid";
}

std::string_view role_name(FileRole role) {
    switch (role) {
    case FileRole::Source:
        return "source";
    case FileRole::LocalHeader:
        return "local-header";
    case FileRole::SystemHeader:
        return "system-header";
    case FileRole::ToolchainResource:
        return "toolchain-resource";
    case FileRole::ForcedInclude:
        return "forced-include";
    case FileRole::MacroFile:
        return "macro-file";
    case FileRole::Pch:
        return "pch";
    case FileRole::Library:
        return "library";
    case FileRole::Object:
        return "object";
    case FileRole::PackageMetadata:
        return "package-metadata";
    case FileRole::SearchPath:
        return "search-path";
    }
    return "unknown";
}

ScanBackend parse_backend(std::string_view name) {
    if (name == "auto") {
        return ScanBackend::Auto;
    }
    if (name == "legacy") {
        return ScanBackend::Legacy;
    }
    if (name == "gcc") {
        return ScanBackend::Gcc;
    }
    if (name == "clang") {
        return ScanBackend::Clang;
    }
    throw Error("backend must be auto, legacy, gcc or clang", 2);
}

std::string DependencyScanResult::serialize() const {
    Strings file_records;
    for (const auto &f : files) {
        file_records.push_back(pack({f.path, byte(f.role), byte(f.evidence)}));
    }
    Strings provided;
    for (const auto &m : provides) {
        provided.push_back(pack_module(m));
    }
    Strings required;
    for (const auto &m : requires_modules) {
        required.push_back(pack_module(m));
    }
    Strings absent;
    for (const auto &m : missing) {
        absent.push_back(pack({m.spelling, m.reason}));
    }
    return pack({std::string(kScanFormat), source, backend, scanner,
                 pack(file_records), pack(provided), pack(required),
                 pack(absent), byte(status), pack(diagnostics)});
}

DependencyScanResult DependencyScanResult::parse(std::string_view data) {
    auto f = unpack(data);
    if (f.size() != 10 || f[0] != kScanFormat) {
        throw Error("invalid scan record");
    }
    DependencyScanResult out;
    out.source = f[1];
    out.backend = f[2];
    out.scanner = f[3];
    for (const auto &record : unpack(f[4])) {
        auto r = unpack(record);
        if (r.size() != 3) {
            throw Error("invalid scan record");
        }
        out.files.push_back({r[0], enum_from(r[1], FileRole::SearchPath),
                             enum_from(r[2], Evidence::Inferred)});
    }
    for (const auto &record : unpack(f[5])) {
        out.provides.push_back(unpack_module(record));
    }
    for (const auto &record : unpack(f[6])) {
        out.requires_modules.push_back(unpack_module(record));
    }
    for (const auto &record : unpack(f[7])) {
        auto r = unpack(record);
        if (r.size() != 2) {
            throw Error("invalid scan record");
        }
        out.missing.push_back({r[0], r[1]});
    }
    out.status = enum_from(f[8], ScanStatus::Invalid);
    out.diagnostics = unpack(f[9]);
    return out;
}

namespace {
// Translation phase 2: removes backslash-newline pairs (their positions in
// the result, in order, go to splices).
std::string spliced(std::string_view source,
                    std::vector<std::size_t> *splices = nullptr) {
    std::string out;
    out.reserve(source.size());
    for (std::size_t i = 0; i < source.size(); ++i) {
        if (source[i] == '\\') {
            auto j = i + 1;
            while (j < source.size() &&
                   (source[j] == ' ' || source[j] == '\t')) {
                ++j; // GCC and Clang accept whitespace before the newline
            }
            if (j < source.size() && source[j] == '\n') {
                i = j;
                if (splices != nullptr) {
                    splices->push_back(out.size());
                }
                continue;
            }
            if (j + 1 < source.size() && source[j] == '\r' &&
                source[j + 1] == '\n') {
                i = j + 1;
                if (splices != nullptr) {
                    splices->push_back(out.size());
                }
                continue;
            }
        }
        out.push_back(source[i]);
    }
    return out;
}

bool identifier_start(char c) {
    return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_' ||
           (static_cast<unsigned char>(c) >= 0x80);
}

bool identifier_char(char c) {
    return identifier_start(c) || std::isdigit(static_cast<unsigned char>(c));
}
} // namespace

ModuleDirectives module_directives(std::string_view source) {
    ModuleDirectives out;
    std::vector<std::size_t> splices;
    const auto text = spliced(source, &splices);
    const auto n = text.size();
    std::size_t i = 0;

    // The dependency signature (see ModuleDirectives::signature).
    std::string signature;
    bool hazard = false;
    auto offset = [&](std::string_view token) {
        return static_cast<std::size_t>(token.data() - text.data());
    };
    auto line_end = [&](std::size_t from) {
        auto end = text.find('\n', from);
        return end == std::string::npos ? n : end;
    };
    // Each entry is "<physical line> <text>\n": what depends on line numbers
    // (__LINE__ in a condition, even through a header's macro) then sees an
    // entry change. Offsets come in increasing order.
    std::size_t counted = 0, line = 1, splice = 0;
    auto entry = [&](std::size_t start, std::size_t end) {
        for (; counted < start; ++counted) {
            line += text[counted] == '\n' ? 1 : 0;
        }
        for (; splice < splices.size() && splices[splice] <= start; ++splice) {
            ++line;
        }
        signature += std::to_string(line);
        signature.push_back(' ');
        signature.append(text, start, end - start);
        signature.push_back('\n');
    };

    // The kinds of token this needs: identifiers, a few punctuators and
    // header names; literals and comments are skipped whole.
    enum class Kind : std::uint8_t { End, Newline, Identifier, Other };
    struct Token {
        Kind kind = Kind::End;
        std::string_view text;
    };
    auto skip_literal = [&](std::size_t quote) {
        // quote: the opening ' or "; ends after the closing one or the line.
        const char q = text[quote];
        std::size_t j = quote + 1;
        while (j < n && text[j] != q && text[j] != '\n') {
            j += text[j] == '\\' ? 2 : 1;
        }
        return std::min(n, j + 1);
    };
    auto skip_raw = [&](std::size_t quote) {
        // R"delim( ... )delim"
        auto open = text.find('(', quote + 1);
        if (open == std::string::npos || open - quote - 1 > 16) {
            return skip_literal(quote);
        }
        auto close = ")" + text.substr(quote + 1, open - quote - 1) + "\"";
        auto end = text.find(close, open + 1);
        if (end == std::string::npos) {
            hazard = true; // the rest is hidden here, maybe not there
            return n;
        }
        return end + close.size();
    };
    auto next = [&]() -> Token {
        for (;;) {
            while (i < n &&
                   (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' ||
                    text[i] == '\f' || text[i] == '\v')) {
                ++i;
            }
            if (i >= n) {
                return {};
            }
            if (text.compare(i, 2, "//") == 0) {
                while (i < n && text[i] != '\n') {
                    ++i;
                }
                continue;
            }
            if (text.compare(i, 2, "/*") == 0) {
                auto end = text.find("*/", i + 2);
                hazard = hazard || end == std::string::npos;
                i = end == std::string::npos ? n : end + 2;
                continue; // a comment is whitespace, even across lines
            }
            const auto start = i;
            const char c = text[i];
            if (c == '\n') {
                ++i;
                return {Kind::Newline, std::string_view(text).substr(start, 1)};
            }
            if (identifier_start(c)) {
                while (i < n && identifier_char(text[i])) {
                    ++i;
                }
                auto word = std::string_view(text).substr(start, i - start);
                if (i < n && text[i] == '"') {
                    // Encoding prefixes and raw strings.
                    if (word == "R" || word == "u8R" || word == "uR" ||
                        word == "UR" || word == "LR") {
                        i = skip_raw(i);
                        return {Kind::Other, std::string_view(text).substr(
                                                 start, i - start)};
                    }
                    if (word == "u8" || word == "u" || word == "U" ||
                        word == "L") {
                        i = skip_literal(i);
                        return {Kind::Other, std::string_view(text).substr(
                                                 start, i - start)};
                    }
                }
                if (i < n && text[i] == '\'' &&
                    (word == "u8" || word == "u" || word == "U" ||
                     word == "L")) {
                    i = skip_literal(i);
                    return {Kind::Other,
                            std::string_view(text).substr(start, i - start)};
                }
                if (word == "_Pragma" || word == "__pragma" ||
                    word == "__COUNTER__") {
                    hazard = true;
                }
                return {Kind::Identifier, word};
            }
            if (std::isdigit(static_cast<unsigned char>(c)) != 0 ||
                (c == '.' && i + 1 < n &&
                 std::isdigit(static_cast<unsigned char>(text[i + 1])) != 0)) {
                // pp-number, with digit separators and exponent signs.
                ++i;
                while (i < n) {
                    const char d = text[i];
                    if ((d == '+' || d == '-') &&
                        std::string_view("eEpP").find(text[i - 1]) !=
                            std::string_view::npos) {
                        ++i;
                    } else if (identifier_char(d) || d == '.' ||
                               (d == '\'' && i + 1 < n &&
                                identifier_char(text[i + 1]))) {
                        ++i;
                    } else {
                        break;
                    }
                }
                return {Kind::Other,
                        std::string_view(text).substr(start, i - start)};
            }
            if (c == '"' || c == '\'') {
                i = skip_literal(i);
                return {Kind::Other,
                        std::string_view(text).substr(start, i - start)};
            }
            if (c == ':' && i + 1 < n && text[i + 1] == ':') {
                i += 2;
                return {Kind::Other, "::"};
            }
            ++i;
            return {Kind::Other, std::string_view(text).substr(start, 1)};
        }
    };

    bool line_start = true;
    while (i < n) {
        auto t = next();
        if (t.kind == Kind::End) {
            break;
        }
        if (t.kind == Kind::Newline) {
            line_start = true;
            continue;
        }
        const bool first = line_start;
        line_start = false;
        if (!first) {
            continue;
        }
        const bool digraph = t.text == "%" && i < n && text[i] == ':';
        if (t.text == "#" || digraph) {
            // A directive: its line is not C++ tokens (#define X import y;).
            const auto start = offset(t.text);
            std::size_t end = n;
            while (i < n) {
                const auto before = i;
                auto u = next();
                if (u.kind == Kind::Newline || u.kind == Kind::End) {
                    end = u.kind == Kind::Newline ? i - 1 : before;
                    line_start = true;
                    break;
                }
            }
            entry(start, end);
            continue;
        }
        if (t.kind != Kind::Identifier) {
            continue;
        }
        auto keyword = t;
        const auto line_start_offset = offset(t.text);
        if (keyword.text == "export") {
            keyword = next();
            if (keyword.kind == Kind::Newline) {
                line_start = true;
                continue;
            }
        }
        if (keyword.kind != Kind::Identifier ||
            (keyword.text != "module" && keyword.text != "import")) {
            continue;
        }
        // A candidate module or import line, whole (a false candidate only
        // makes the signature longer).
        entry(line_start_offset, line_end(line_start_offset));
        // Header names are lexed only here (after import).
        while (i < n && (text[i] == ' ' || text[i] == '\t')) {
            ++i;
        }
        if (keyword.text == "import" && i < n &&
            (text[i] == '<' || text[i] == '"')) {
            const char close = text[i] == '<' ? '>' : '"';
            auto end = text.find_first_of(std::string{close, '\n'}, i + 1);
            if (end != std::string::npos && text[end] == close) {
                out.found = true;
                out.header_units.push_back(text.substr(i, end - i + 1));
                i = end + 1;
            }
            continue;
        }
        auto after = next();
        if (after.kind == Kind::Newline) {
            line_start = true;
            hazard = true; // continued on the next line
        }
        const bool directive = after.kind == Kind::Identifier ||
                               after.text == ":" ||
                               (keyword.text == "module" && after.text == ";");
        out.found = out.found || directive;
    }
    if (!hazard) {
        out.signature = std::move(signature);
    }
    return out;
}

bool declares_modules(std::string_view source) {
    return module_directives(source).found;
}

void parse_p1689(std::string_view text, DependencyScanResult &out) {
    metrics::Scope timed(metrics::Timer::P1689Parsing);
    auto document = json::parse(text);
    const auto *rules = document.find("rules");
    if (rules == nullptr || !rules->is_array() || rules->array().size() != 1) {
        throw Error("P1689 output must contain exactly one rule");
    }
    parse_p1689_rule(rules->array().front(), out);
}

void parse_p1689_rule(const json::Value &rule, DependencyScanResult &out) {
    if (!rule.is_object()) {
        throw Error("P1689 rule is not an object");
    }
    auto reference = [](const json::Value &v) {
        ModuleReference m;
        m.name = v.find("logical-name") != nullptr
                     ? v.find("logical-name")->string()
                     : throw Error("P1689 reference without logical-name");
        if (const auto *s = v.find("source-path"); s != nullptr) {
            m.source_path = s->string();
        }
        if (const auto *l = v.find("lookup-method"); l != nullptr) {
            m.lookup = l->string();
            m.kind = ModuleKind::HeaderUnit;
        } else if (m.name.find(':') != std::string::npos) {
            m.kind = ModuleKind::Partition;
        }
        if (const auto *i = v.find("is-interface"); i != nullptr) {
            m.interface = std::get<bool>(i->data);
        }
        return m;
    };
    if (const auto *p = rule.find("provides"); p != nullptr) {
        for (const auto &v : p->array()) {
            out.provides.push_back(reference(v));
        }
    }
    if (const auto *r = rule.find("requires"); r != nullptr) {
        for (const auto &v : r->array()) {
            out.requires_modules.push_back(reference(v));
        }
    }
}

void apply_depfile(std::string_view depfile, const Compiler &compiler,
                   const Strings &flags, const fs::path &source,
                   DependencyScanResult &out) {
    std::map<std::string, FileRole> forced;
    for (std::size_t i = 0; i + 1 < flags.size(); ++i) {
        if (flags[i] == "-include") {
            forced.emplace(cxx::absolute(flags[i + 1]).string(),
                           FileRole::ForcedInclude);
        } else if (flags[i] == "-imacros") {
            forced.emplace(cxx::absolute(flags[i + 1]).string(),
                           FileRole::MacroFile);
        }
    }
    Strings resources;
    for (const auto &root : compiler.include_roots) {
        // Normalized first: Clang reaches libstdc++ as
        // ".../lib/gcc/<target>/<v>/../../../../include/c++/<v>".
        auto normalized = cxx::absolute(root).string();
        if (normalized.find("/lib/gcc/") != std::string::npos ||
            normalized.find("/lib/clang/") != std::string::npos) {
            resources.push_back(normalized);
        }
    }

    const auto source_path = cxx::absolute(source).string();
    std::unordered_set<std::string> seen;
    for (const auto &entry : dependencies(depfile)) {
        auto path = cxx::absolute(entry).string();
        if (!seen.insert(path).second) {
            continue;
        }
        std::error_code ec;
        if (!fs::exists(path, ec)) {
            // -MG lists unresolved includes as spelled in the source.
            out.missing.push_back({entry,
                                   "include not found (reported by -MG; may be "
                                   "generated or provided by a package)"});
            continue;
        }
        FileDependency dependency{path, FileRole::LocalHeader,
                                  Evidence::Observed};
        if (path == source_path) {
            dependency.role = FileRole::Source;
        } else if (auto f = forced.find(path); f != forced.end()) {
            dependency.role = f->second;
        } else if (std::ranges::any_of(resources, [&](const auto &r) {
                       return within(path, r);
                   })) {
            dependency.role = FileRole::ToolchainResource;
        } else if (system_header(compiler, path)) {
            dependency.role = FileRole::SystemHeader;
        }
        out.files.push_back(std::move(dependency));
    }
}

Scanner::Scanner(const Options &options, Compiler &compiler, Cache &cache,
                 Log &log, ExecutionPolicy policy)
    : options_(options), compiler_(compiler), cache_(cache), log_(log),
      policy_(policy) {}

std::optional<std::string> Scanner::clang_scanner() {
    std::lock_guard guard(probe_mutex_);
    if (clang_scanner_) {
        return *clang_scanner_;
    }
    clang_scanner_.emplace(std::nullopt);
    if (compiler_.family != "clang") {
        return std::nullopt;
    }

    // The scanner must come from the same LLVM release: the one beside the
    // driver first, then versioned and unversioned names on PATH. The
    // choice is kept per toolchain identity (PATH is part of it) and
    // revalidated by the directories searched and the scanner chosen; a
    // relative PATH entry depends on the working directory: never kept.
    const auto driver_dir = fs::path(compiler_.command.front()).parent_path();
    Strings search_path;
    {
        const auto path = env("PATH");
        std::size_t begin = 0;
        while (begin <= path.size()) {
            auto end = path.find(':', begin);
            if (end == std::string::npos) {
                end = path.size();
            }
            search_path.push_back(path.substr(begin, end - begin));
            begin = end + 1;
        }
    }
    const bool persistent =
        compiler_.cacheable && !compiler_.identity.empty() &&
        std::ranges::none_of(search_path, [](const std::string &entry) {
            return entry.empty() || entry.front() != '/';
        });
    const auto name = "compiler-scanner-" +
                      hash(pack({std::string(format_version),
                                 compiler_.identity, pack(compiler_.command)}));
    const auto meta = cache_.root / "metadata" / name;
    std::optional<Lock> lock;
    if (persistent) {
        lock.emplace(cache_.lock_path(name));
        if (safe_file(meta)) {
            try {
                auto m = Manifest::parse(read_file(meta));
                std::string reason;
                bool refreshed = false;
                if (m.extra.size() == 1 &&
                    m.valid(reason, refreshed, policy_)) {
                    if (refreshed) {
                        atomic_write(meta, m.serialize());
                    }
                    if (!m.extra[0].empty()) {
                        clang_scanner_.emplace(m.extra[0]);
                    }
                    log_.message("Scanner: " + m.extra[0] + " (identity HIT)");
                    return *clang_scanner_;
                }
                log_.message("Scanner identity MISS: " + reason);
            } catch (const Error &e) {
                log_.message("Scanner identity ignored: " +
                             std::string(e.what()));
            }
        }
    }

    metrics::Scope timed(metrics::Timer::ScannerIdentification);
    Manifest observed;
    observed.add_directory(driver_dir);
    for (const auto &entry : search_path) {
        if (!entry.empty()) {
            observed.add_directory(entry);
        }
    }
    auto version =
        version_of(process({compiler_.command.front(), "--version"}).output);
    auto major = version.substr(0, version.find('.'));
    Strings candidates{(driver_dir / "clang-scan-deps").string(),
                       "clang-scan-deps-" + major, "clang-scan-deps"};
    for (const auto &candidate : candidates) {
        std::string path;
        try {
            path = candidate.find('/') == std::string::npos
                       ? find_executable(candidate)
                       : candidate;
        } catch (const Error &) {
            continue;
        }
        if (::access(path.c_str(), X_OK) != 0) {
            continue;
        }
        auto r = process({path, "--version"});
        auto found = version_of(r.output);
        if (r.code == 0 && !found.empty() &&
            major_minor(found) == major_minor(version)) {
            clang_scanner_.emplace(path + " (" + found + ")");
            // Its metadata, not its digest (tens of MiB): any change to
            // the file only repeats this probe, whose version check
            // decides.
            observed.add_directory(path);
            break;
        }
        log_.message("Scanner " + path + " (" + found +
                     ") does not match the compiler (" + version + ")");
    }
    if (lock) {
        observed.extra = {clang_scanner_->value_or("")};
        atomic_write(meta, observed.serialize());
    }
    log_.message("Scanner: " + clang_scanner_->value_or("") +
                 " (identity MISS)");
    return *clang_scanner_;
}

bool Scanner::gcc_p1689() {
    std::lock_guard guard(probe_mutex_);
    if (compiler_.capabilities.p1689 == Capability::Unknown) {
        compiler_.capabilities.p1689 = Capability::Unavailable;
        if (compiler_.family == "gcc") {
            metrics::Scope timed(metrics::Timer::ScannerIdentification);
            TempDir temp(cache_.root / "temporary");
            auto r = process(
                {compiler_.command.front(), "-std=c++20", "-fmodules-ts",
                 "-fdeps-format=p1689r5",
                 "-fdeps-file=" + (temp.path / "probe.ddi").string(),
                 "-fdeps-target=probe.o", "-E", "-x", "c++", "/dev/null", "-o",
                 "/dev/null", "-MD", "-MF", (temp.path / "probe.d").string()},
                temp.path);
            if (r.code == 0 && fs::exists(temp.path / "probe.ddi")) {
                compiler_.capabilities.p1689 = Capability::Available;
            }
        }
    }
    return compiler_.capabilities.p1689 == Capability::Available;
}

fs::path scan_input(const ScanRequest &request, std::string_view text,
                    const fs::path &directory) {
    const auto &source = request.source;
    if (!request.stdin_text && !text.starts_with("#!")) {
        return source;
    }
    private_dir(directory);
    auto copy = directory / source.filename();
    write_file(copy, effective_source(std::string(text),
                                      cxx::absolute(source).string()));
    return copy;
}

void restore_source(DependencyScanResult &result, const fs::path &unit,
                    const fs::path &source) {
    const auto copy = cxx::absolute(unit).string();
    const auto original = cxx::absolute(source).string();
    if (copy == original) {
        return;
    }
    for (auto &f : result.files) {
        if (f.path == copy) {
            f.path = original;
        }
    }
    for (auto *modules : {&result.provides, &result.requires_modules}) {
        for (auto &m : *modules) {
            if (m.source_path == copy) {
                m.source_path = original;
            }
        }
    }
}

Strings Scanner::flags_for(const ScanRequest &request) const {
    Strings flags = compiler_.compile_flags;
    // The source directory leads quote lookup, as when compiling.
    if (flags.size() > 1 && flags[0] == "-iquote") {
        flags[1] = cxx::absolute(request.source).parent_path().string();
    }
    append(flags, request.extra_flags);
    return flags;
}

ScanBackend Scanner::select(const ScanRequest &request,
                            const ModuleDirectives &directives) {
    if (request.backend != ScanBackend::Auto) {
        return request.backend;
    }
    if (!directives.found) {
        return ScanBackend::Legacy;
    }
    if (compiler_.family == "clang") {
        return ScanBackend::Clang;
    }
    return ScanBackend::Gcc;
}

std::string Scanner::cache_identity(const ScanRequest &request,
                                    ScanBackend backend) {
    // The scanner's own identity (path and version) for clang-scan-deps;
    // GCC's is the compiler's.
    std::string scanner;
    if (backend == ScanBackend::Clang) {
        scanner = clang_scanner().value_or("none");
    }
    return hash(
        pack({std::string(format_version), std::string(kScanFormat),
              // The request too: an automatic selection can move to a
              // module backend that an explicit legacy request does not.
              byte(request.backend), byte(backend), scanner,
              request.installed ? "installed" : "project",
              cxx::absolute(request.source).string(), pack(flags_for(request)),
              options_.pch
                  ? (options_.pch_header.empty() ? "pch:" + hash(default_pch)
                                                 : "pch:" + options_.pch_header)
                  : "no-pch",
              environment_identity(), fs::current_path().string()}));
}

DependencyScanResult Scanner::scan(const ScanRequest &request) {
    Pending pending;
    if (auto hit = lookup(request, pending)) {
        return std::move(*hit);
    }
    return complete(request, pending,
                    run(request, pending.backend, pending.text));
}

std::optional<DependencyScanResult> Scanner::lookup(const ScanRequest &request,
                                                    Pending &pending) {
    pending.window = InputWindow::open();
    pending.text =
        request.stdin_text ? *request.stdin_text : read_file(request.source);
    const auto directives = module_directives(pending.text);
    pending.backend = select(request, directives);
    pending.cacheable =
        !request.stdin_text && request.use_cache && compiler_.cacheable;
    if (!pending.cacheable) {
        return std::nullopt;
    }
    // Keyed on the dependency signature when there is one: an edit outside
    // directives and module lines (the program itself) reuses the scan.
    pending.signature = directives.signature;
    pending.identity = artifact_identity(
        ArtifactKind::DependencyScan, compiler_.identity, {},
        cache_identity(request, pending.backend),
        {pending.signature ? "signature:" + hash(*pending.signature)
                           : "text:" + hash(pending.text)});
    auto store = ArtifactStore::global(cache_);
    if (auto found =
            store.lookup(ArtifactKind::DependencyScan, compiler_.identity,
                         pending.identity, policy_)) {
        try {
            auto result = DependencyScanResult::parse(read_file(found->path));
            result.cached = true;
            log_.message("Scan cache: HIT " + request.source.string());
            return result;
        } catch (const Error &e) {
            log_.message("Scan cache ignored: " + std::string(e.what()));
        }
    }
    IncludeLookups(search_roots(request), cache_.root,
                   compiler_.family == "gcc")
        .observe_search(pending.search);
    return std::nullopt;
}

Strings Scanner::search_roots(const ScanRequest &request) const {
    // Each unit's own directory is its first quoted search directory,
    // whichever unit discovery was keyed on.
    Strings roots = compiler_.include_roots;
    roots.push_back(cxx::absolute(request.source).parent_path().string());
    const auto &extra = request.extra_flags;
    for (std::size_t i = 0; i < extra.size(); ++i) {
        for (std::string_view prefix :
             {"-iquote", "-isystem", "-idirafter", "-I"}) {
            if (extra[i] == prefix && i + 1 < extra.size()) {
                roots.push_back(extra[++i]);
                break;
            }
            if (extra[i].starts_with(prefix) &&
                extra[i].size() > prefix.size()) {
                roots.push_back(extra[i].substr(prefix.size()));
                break;
            }
        }
    }
    return roots;
}

DependencyScanResult Scanner::complete(const ScanRequest &request,
                                       const Pending &pending,
                                       DependencyScanResult result) {
    const bool cacheable = pending.cacheable;
    const auto &identity = pending.identity;
    auto store = ArtifactStore::global(cache_);
    if (!compiler_.cacheable && result.status == ScanStatus::Complete) {
        result.status = ScanStatus::Inconclusive;
        result.diagnostics.push_back("opaque compilation: " +
                                     compiler_.bypass_reason);
    }

    // Only complete results are stored; partial ones are recomputed.
    if (cacheable && result.status == ScanStatus::Complete) {
        try {
            Artifact artifact;
            artifact.kind = ArtifactKind::DependencyScan;
            artifact.identity = identity;
            artifact.toolchain = compiler_.identity;
            artifact.flags = flags_for(request);
            artifact.validation = ValidationPolicy::External;
            // The source is in the identity: its text, or its signature
            // (then its other contents are free to change, and are not
            // recorded).
            const auto source = cxx::absolute(request.source).string();
            if (!pending.signature) {
                artifact.inputs.add_file(request.source);
            }
            // New files in the search path could change what is found:
            // the lookups the scanned files make are observed, with the
            // search directories as they were before the scan.
            IncludeLookups lookups(search_roots(request), cache_.root,
                                   compiler_.family == "gcc");
            lookups.add_forced(flags_for(request));
            lookups.add_source(request.source, pending.text);
            for (const auto &p : pending.search.probes()) {
                artifact.inputs.add_probe(p);
            }
            std::string contents;
            for (const auto &f : result.files) {
                if (f.path.starts_with('<')) {
                    continue; // the built-in prefix, part of the identity
                }
                if (pending.signature && f.path == source) {
                    continue;
                }
                artifact.inputs.add_file(f.path, &contents);
                lookups.add_file(f.path, contents);
            }
            // Recorded after the scan: a stamp inside the window means the
            // scanner may have read another version than the one recorded.
            if (auto changed = artifact.inputs.changed_in(pending.window,
                                                          cache_.root, true);
                !changed.empty()) {
                result.status = ScanStatus::Inconclusive;
                result.diagnostics.push_back(
                    "input changed while scanning (not cached): " + changed);
                return result;
            }
            // The source is not among the inputs then: read again, it must
            // still have the signature the scan was keyed on.
            if (pending.signature &&
                module_directives(read_file(request.source)).signature !=
                    pending.signature) {
                result.status = ScanStatus::Inconclusive;
                result.diagnostics.push_back(
                    "source changed while scanning (not cached)");
                return result;
            }
            // After: a candidate changed meanwhile only prevents caching.
            lookups.record(artifact.inputs, pending.window);
            auto serialized = result.serialize();
            store.publish(artifact, [&](const fs::path &out) {
                write_file(out, serialized);
            });
        } catch (const Error &e) {
            log_.message("Scan not cached: " + std::string(e.what()));
        }
    }
    return result;
}

DependencyScanResult Scanner::run(const ScanRequest &request,
                                  ScanBackend backend, const std::string &text,
                                  const ClangBatchEntry *prefetched) {
    DependencyScanResult result;
    result.source = cxx::absolute(request.source).string();
    TempDir temp(cache_.root / "temporary");
    const auto scratch = temp.path / "scratch";
    private_dir(scratch);
    const auto depfile = temp.path / "scan.d";
    const auto target = (temp.path / "unit.o").string();
    auto flags = flags_for(request);
    // A script's "#!" line is not C++: its copy without it is scanned.
    const auto unit = scan_input(request, text, temp.path / "source");

    // The PCH stands for a prefix included before the source.
    std::string builtin_prefix;
    if (options_.pch && is_module_unit(text)) {
        // A forced include would precede the module declaration, which
        // must come first (GCC 14 also ignores PCH files under
        // -fmodules-ts, and rejects those built without it).
        result.diagnostics.push_back(
            "the PCH prefix is not applied to module units");
    } else if (options_.pch) {
        auto prefix = options_.pch_header;
        if (prefix.empty()) {
            prefix = (temp.path / "default-prefix.hpp").string();
            builtin_prefix = cxx::absolute(prefix).string();
            write_file(prefix, std::string(default_pch));
            result.files.push_back(
                {"<built-in PCH prefix>", FileRole::Pch, Evidence::Inferred});
        } else {
            result.files.push_back({cxx::absolute(prefix).string(),
                                    FileRole::Pch, Evidence::Inferred});
        }
        append(flags, {"-include", prefix});
    }

    // Unresolved includes, through the preprocessor's -MG; used directly by
    // the legacy backend and as the fallback when a scanner fails.
    auto preprocess = [&](DependencyScanResult &out) {
        auto args = compiler_.command;
        append(args, flags);
        append(args, {"-x", "c++", unit.string(), "-M", "-MG", "-MF",
                      depfile.string(), "-MT", target});
        auto r = scanner_process(ProcessSpec{args, scratch, false});
        if (r.code != 0) {
            out.status = ScanStatus::Invalid;
            out.diagnostics.push_back("preprocessing failed: " +
                                      failure_text(r));
            return false;
        }
        apply_depfile(read_file(depfile), compiler_, flags, unit, out);
        return true;
    };

    switch (backend) {
    case ScanBackend::Auto:
    case ScanBackend::Legacy: {
        result.backend = "legacy";
        result.scanner = compiler_.command.front() + " -M -MG";
        if (!preprocess(result)) {
            return result;
        }
        if (declares_modules(text)) {
            result.status = ScanStatus::Inconclusive;
            result.diagnostics.push_back(
                "module declarations are not scanned by the legacy backend; "
                "use --backend=gcc or --backend=clang");
        }
        break;
    }
    case ScanBackend::Gcc: {
        result.backend = "gcc-p1689";
        if (compiler_.family != "gcc" || !gcc_p1689()) {
            result.status = ScanStatus::Unsupported;
            result.diagnostics.push_back(
                "GCC P1689 scanning needs GCC 14 or later "
                "(-fdeps-format=p1689r5)");
            return result;
        }
        result.scanner = compiler_.command.front() + " -fdeps-format=p1689r5";
        auto ddi = temp.path / "unit.ddi";
        auto args = compiler_.command;
        append(args, flags);
        // -fmodules-ts also defines __cpp_modules: conditional code then
        // sees a modules-enabled preprocessor.
        append(args, {"-fmodules-ts", "-x", "c++", unit.string(), "-E", "-o",
                      "/dev/null", "-fdeps-format=p1689r5",
                      "-fdeps-file=" + ddi.string(), "-fdeps-target=" + target,
                      "-MD", "-MF", depfile.string(), "-MT", target});
        auto r = scanner_process(ProcessSpec{args, scratch, false});
        if (r.code != 0) {
            result.diagnostics.push_back("P1689 scan failed: " +
                                         failure_text(r));
            if (preprocess(result)) {
                result.status = ScanStatus::Partial;
                result.diagnostics.push_back(
                    "module dependencies unknown: the unit does not "
                    "preprocess yet");
            }
            return result;
        }
        try {
            parse_p1689(read_file(ddi), result);
        } catch (const std::exception &e) {
            result.diagnostics.push_back("invalid P1689 output: " +
                                         std::string(e.what()));
            return result;
        }
        apply_depfile(read_file(depfile), compiler_, flags, unit, result);
        break;
    }
    case ScanBackend::Clang: {
        result.backend = "clang-scan-deps";
        auto scanner = compiler_.family == "clang"
                           ? clang_scanner()
                           : std::optional<std::string>{};
        if (!scanner) {
            result.status = ScanStatus::Unsupported;
            result.diagnostics.push_back(
                compiler_.family == "clang"
                    ? "no clang-scan-deps matching the selected Clang"
                    : "clang-scan-deps scans for a Clang compiler only");
            return result;
        }
        result.scanner = *scanner;
        if (prefetched != nullptr) {
            // Scanned with the other units of one compilation database.
            result.scanner += " (compilation database)";
            try {
                parse_p1689_rule(prefetched->rule, result);
            } catch (const std::exception &e) {
                result.diagnostics.push_back("invalid P1689 output: " +
                                             std::string(e.what()));
                return result;
            }
            apply_depfile(prefetched->depfile, compiler_, flags,
                          prefetched->unit.empty() ? unit
                                                   : fs::path(prefetched->unit),
                          result);
            break;
        }
        Strings args{scanner->substr(0, scanner->find(" (")), "-format=p1689",
                     "--"};
        append(args, compiler_.command);
        append(args, flags);
        append(args, {"-x", is_interface_unit(text) ? "c++-module" : "c++",
                      "-c", unit.string(), "-o", target, "-MD", "-MF",
                      depfile.string(), "-MT", target});
        auto r = scanner_process(ProcessSpec{args, scratch, false});
        if (r.code != 0 || !fs::exists(depfile)) {
            result.diagnostics.push_back("clang-scan-deps failed: " +
                                         failure_text(r));
            if (preprocess(result)) {
                result.status = ScanStatus::Partial;
                result.diagnostics.push_back(
                    "module dependencies unknown: the unit does not "
                    "preprocess yet");
            }
            return result;
        }
        try {
            parse_p1689(r.output, result);
        } catch (const std::exception &e) {
            result.diagnostics.push_back("invalid P1689 output: " +
                                         std::string(e.what()));
            return result;
        }
        apply_depfile(read_file(depfile), compiler_, flags, unit, result);
        break;
    }
    }

    restore_source(result,
                   prefetched != nullptr && !prefetched->unit.empty()
                       ? fs::path(prefetched->unit)
                       : unit,
                   request.source);

    // Constructs whose effect a depfile cannot represent (negative
    // __has_include queries, token pasting into names, ...) keep the
    // launcher's conservative policy.
    if (result.status == ScanStatus::Invalid) {
        result.status = ScanStatus::Complete;
    }
    // The built-in prefix is the launcher's own text (identified by its
    // version), written to a temporary file: the Pch entry stands for it.
    if (!builtin_prefix.empty()) {
        std::erase_if(result.files, [&](const FileDependency &f) {
            return f.path == builtin_prefix;
        });
    }
    bool once_noted = false;
    PreprocessingHazards hazards;
    std::string importing_header;
    for (const auto &f : result.files) {
        if (f.evidence != Evidence::Observed) {
            continue;
        }
        const bool system = f.role == FileRole::SystemHeader ||
                            f.role == FileRole::ToolchainResource ||
                            request.installed;
        auto contents = request.stdin_text && f.path == result.source
                            ? *request.stdin_text
                            : read_file(f.path);
        if (!hazards.found()) {
            hazards.add(contents, system, f.path);
            if (hazards.found()) {
                result.diagnostics.push_back(
                    "opaque or volatile preprocessing construct: " +
                    hazards.reason());
                if (result.status == ScanStatus::Complete) {
                    result.status = ScanStatus::Inconclusive;
                }
            }
        }
        // The backend was selected from the unit's own text; an included
        // header can import too ("import m;" is valid in a header).
        if (backend == ScanBackend::Legacy && !system &&
            f.role != FileRole::Source && importing_header.empty() &&
            declares_modules(contents)) {
            importing_header = f.path;
        }
        // -fmodules-ts defines __cpp_modules, which an ordinary GCC
        // compilation does not: code testing it preprocesses differently.
        if (backend == ScanBackend::Gcc && !system &&
            contents.find("__cpp_modules") != std::string::npos) {
            result.diagnostics.push_back(
                "scanned with -fmodules-ts, which defines __cpp_modules: " +
                f.path + " tests it");
        }
        // GCC identifies "#pragma once" files by contents, size and mtime:
        // a second header identical to one already read is skipped and
        // missing from the depfile (Clang compares file identity).
        if (!system && !once_noted && compiler_.family == "gcc" &&
            f.role != FileRole::Source &&
            contents.find("#pragma once") != std::string::npos) {
            once_noted = true;
            result.diagnostics.push_back(
                "GCC skips a #pragma once header identical (contents and "
                "timestamp) to one already included, and does not report "
                "it; such copies are not listed");
        }
    }
    if (!importing_header.empty()) {
        if (request.backend == ScanBackend::Auto) {
            auto module_scan =
                run(request,
                    compiler_.family == "clang" ? ScanBackend::Clang
                                                : ScanBackend::Gcc,
                    text);
            module_scan.diagnostics.push_back(
                "an included header imports modules (" + importing_header +
                "): scanned with " + module_scan.backend);
            return module_scan;
        }
        result.diagnostics.push_back(
            "an included header imports modules, which the legacy backend "
            "does not scan: " +
            importing_header);
        if (result.status == ScanStatus::Complete) {
            result.status = ScanStatus::Inconclusive;
        }
    }
    if (!result.missing.empty() && result.status != ScanStatus::Invalid) {
        result.status = ScanStatus::Partial;
    }
    return result;
}

std::vector<DependencyScanResult>
Scanner::scan_all(const std::vector<ScanRequest> &requests) {
    std::vector<DependencyScanResult> results(requests.size());
    std::vector<Pending> pending(requests.size());
    std::vector<char> hit(requests.size(), 0);
    // Each scan blocks on one child process: workers bound both.
    auto policy = policy_;
    policy.max_workers =
        std::max(1U, std::min(policy.max_workers, policy.max_subprocesses));
    auto begin = Clock::now();
    parallel_for(policy, requests.size(), [&](std::size_t i) {
        if (auto found = lookup(requests[i], pending[i])) {
            results[i] = std::move(*found);
            hit[i] = 1;
        }
    });
    log_.timing("Dependency scan / stored results (lookup, validation)", begin);
    begin = Clock::now();

    // Units for clang-scan-deps go through one compilation database: one
    // process shares its file and directive caches across units (3x less
    // work than a process per unit for 17 small module units here).
    std::vector<std::size_t> clang;
    for (std::size_t i = 0; i < requests.size(); ++i) {
        if (hit[i] == 0 && pending[i].backend == ScanBackend::Clang) {
            clang.push_back(i);
        }
    }
    std::map<std::size_t, ClangBatchEntry> batch;
    // CXX_EXECUTE_CLANG_BATCH=0 scans each unit separately (diagnostics
    // and benchmarks).
    if (clang.size() > 1 && !options_.pch && compiler_.family == "clang" &&
        env("CXX_EXECUTE_CLANG_BATCH") != "0") {
        batch = clang_batch(requests, pending, clang);
    }

    parallel_for(policy, requests.size(), [&](std::size_t i) {
        if (hit[i] != 0) {
            return;
        }
        auto entry = batch.find(i);
        results[i] =
            complete(requests[i], pending[i],
                     run(requests[i], pending[i].backend, pending[i].text,
                         entry != batch.end() ? &entry->second : nullptr));
    });
    if (std::ranges::any_of(hit, [](char h) { return h == 0; })) {
        log_.timing("Dependency scan / scanners and recording", begin);
    }
    return results;
}

std::map<std::size_t, ClangBatchEntry>
Scanner::clang_batch(const std::vector<ScanRequest> &requests,
                     const std::vector<Pending> &pending,
                     const std::vector<std::size_t> &units) {
    std::map<std::size_t, ClangBatchEntry> out;
    auto scanner = clang_scanner();
    if (!scanner) {
        return out;
    }
    auto begin = Clock::now();
    TempDir temp(cache_.root / "temporary");
    const auto scratch = temp.path / "scratch";
    private_dir(scratch);
    std::string database = "[";
    std::map<std::string, std::size_t> by_output;
    std::map<std::size_t, std::string> units_by_index;
    for (std::size_t n = 0; n < units.size(); ++n) {
        const auto i = units[n];
        const auto stem = temp.path / ("unit-" + std::to_string(n));
        const auto target = stem.string() + ".o";
        const auto unit =
            scan_input(requests[i], pending[i].text,
                       temp.path / ("source-" + std::to_string(n)));
        units_by_index.emplace(i, unit.string());
        Strings args = compiler_.command;
        append(args, flags_for(requests[i]));
        append(args,
               {"-x", is_interface_unit(pending[i].text) ? "c++-module" : "c++",
                "-c", unit.string(), "-o", target, "-MD", "-MF",
                stem.string() + ".d", "-MT", target});
        std::string arguments = "[";
        for (std::size_t a = 0; a < args.size(); ++a) {
            arguments += (a != 0 ? "," : "") + json::quote(args[a]);
        }
        database += std::string(n != 0 ? "," : "") + "{\"directory\":" +
                    json::quote(fs::current_path().string()) +
                    ",\"file\":" + json::quote(unit.string()) +
                    ",\"output\":" + json::quote(target) +
                    ",\"arguments\":" + arguments + "]}";
        by_output.emplace(target, i);
    }
    database += "]";
    const auto database_path = temp.path / "compile_commands.json";
    write_file(database_path, database);

    auto jobs = std::max(1U, policy_.max_subprocesses);
    auto r = scanner_process(
        ProcessSpec{{scanner->substr(0, scanner->find(" (")),
                     "-compilation-database=" + database_path.string(),
                     "-format=p1689", "-j", std::to_string(jobs)},
                    scratch,
                    false});
    // Any failure: every unit is scanned on its own, which reports (and
    // recovers from) the failing ones individually.
    if (r.code != 0) {
        log_.message("clang-scan-deps compilation database failed; scanning "
                     "units separately");
        return {};
    }
    try {
        auto document = json::parse(r.output);
        const auto *rules = document.find("rules");
        if (rules == nullptr || !rules->is_array() ||
            rules->array().size() != units.size()) {
            throw Error("unexpected number of rules");
        }
        for (const auto &rule : rules->array()) {
            const auto *output = rule.find("primary-output");
            if (output == nullptr || !output->is_string()) {
                throw Error("rule without primary-output");
            }
            auto unit = by_output.find(output->string());
            if (unit == by_output.end() || out.contains(unit->second)) {
                throw Error("unknown or repeated primary-output");
            }
            auto depfile = fs::path(output->string()).replace_extension(".d");
            out.emplace(unit->second,
                        ClangBatchEntry{rule, read_file(depfile),
                                        units_by_index.at(unit->second)});
        }
    } catch (const Error &e) {
        log_.message("clang-scan-deps compilation database output not used: " +
                     std::string(e.what()));
        return {};
    }
    log_.timing("Clang batch scan", begin);
    return out;
}

} // namespace cxx
