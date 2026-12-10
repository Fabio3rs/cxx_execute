#include "internal.hpp"
#include "sha256.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <optional>
#include <sstream>
#include <sys/stat.h>
#include <unordered_map>

namespace cxx {
namespace {
constexpr std::size_t kMaxSearchDirectories = 20000;
// Below this many records, starting threads costs more than it saves.
constexpr std::size_t kParallelValidationThreshold = 512;
constexpr std::size_t kValidationChunk = 64;

std::string_view without_trailing_slashes(std::string_view path) {
    while (path.size() > 1 && path.back() == '/') {
        path.remove_suffix(1);
    }
    return path;
}

// Lexical parent of an absolute, lexically normal path.
std::string_view lexical_parent(std::string_view path) {
    auto slash = path.rfind('/');
    return slash == 0 || slash == std::string_view::npos
               ? std::string_view("/")
               : path.substr(0, slash);
}

struct Lstat {
    bool probed = false;
    bool exists = false;
    struct stat status{};
};

Lstat probe(std::string_view path) {
    Lstat out;
    out.probed = true;
    std::string name(path);
    out.exists = ::lstat(name.c_str(), &out.status) == 0;
    return out;
}

// Resolves canonical paths for one validation. Each path, recorded or
// ancestor, is inspected once with lstat(); a non-symlink inside an
// unchanged, symlink-free ancestry is its own canonical path, so the common
// case builds no strings. Keys view the manifest's own path strings.
class Resolver {
  public:
    struct Node {
        Lstat lstat;
        bool resolved = false;
        bool missing = false;
        bool identity = false;
        std::string canonical;
    };

    void seed(std::string_view path, const Lstat &result) {
        nodes_[without_trailing_slashes(path)].lstat = result;
    }

    Node &node(std::string_view path) {
        auto &n = nodes_[without_trailing_slashes(path)];
        if (!n.lstat.probed) {
            n.lstat = probe(without_trailing_slashes(path));
        }
        return n;
    }

    // Current metadata, following a final symlink.
    FileStat stat(std::string_view path) {
        auto &n = node(path);
        if (!n.lstat.exists) {
            return {};
        }
        return S_ISLNK(n.lstat.status.st_mode) ? file_stat(std::string(path))
                                               : to_file_stat(n.lstat.status);
    }

    bool canonical_equals(std::string_view path, std::string_view expected) {
        path = without_trailing_slashes(path);
        const auto &n = resolve(path);
        if (n.missing) {
            return expected == "missing";
        }
        return n.identity ? expected == path : expected == n.canonical;
    }

  private:
    const Node &resolve(std::string_view path) {
        static const Node root{.lstat = {},
                               .resolved = true,
                               .missing = false,
                               .identity = true,
                               .canonical = {}};
        if (path == "/") {
            return root;
        }
        auto &n = node(path);
        if (n.resolved) {
            return n;
        }
        n.resolved = true;
        if (!n.lstat.exists) {
            n.missing = true;
        } else if (S_ISLNK(n.lstat.status.st_mode)) {
            n.canonical = link_fingerprint(std::string(path));
            n.missing = n.canonical == "missing";
        } else {
            auto parent_path = lexical_parent(path);
            const auto &parent = resolve(parent_path);
            if (parent.missing) {
                n.missing = true;
            } else if (parent.identity) {
                n.identity = true;
            } else {
                n.canonical = parent.canonical;
                if (n.canonical != "/") {
                    n.canonical += '/';
                }
                n.canonical += path.substr(path.rfind('/') + 1);
            }
        }
        return n;
    }

    std::unordered_map<std::string_view, Node> nodes_;
};

std::optional<Digest> hash_file(const std::string &path) {
    metrics::Scope timed(metrics::Timer::Hashing);
    metrics::count(metrics::Counter::FilesHashed);
    Fd fd = open_read(path);
    if (fd.value < 0) {
        return std::nullopt;
    }
    sha256::Hasher hasher;
    if (!read_chunks(fd.value, [&](const char *data, std::size_t n) {
            metrics::count(metrics::Counter::BytesHashed, n);
            hasher.update(data, n);
        })) {
        return std::nullopt;
    }
    return hasher.finish();
}
} // namespace

FileRecord inspect_file(const std::string &path, std::string *contents) {
    // O_NONBLOCK: a FIFO is rejected below instead of blocking the open
    // until some writer appears. It does not affect regular files.
    Fd fd = open_read(path, O_NONBLOCK);
    struct stat before{};
    if (fd.value < 0 || ::fstat(fd.value, &before) != 0 ||
        !S_ISREG(before.st_mode)) {
        throw Error("untrackable dependency: " + path);
    }
    const auto observed = to_file_stat(before);
    metrics::Scope timed(metrics::Timer::Hashing);
    metrics::count(metrics::Counter::FilesHashed);
    metrics::count(metrics::Counter::BytesHashed, observed.size);

    sha256::Hasher hasher;
    std::string text;
    if (contents != nullptr) {
        text.reserve(observed.size);
    }
    const bool read =
        read_chunks(fd.value, [&](const char *data, std::size_t n) {
            hasher.update(data, n);
            if (contents != nullptr) {
                text.append(data, n);
            }
        });
    struct stat after{};
    // The descriptor detects writes during the read; the path detects a
    // replacement (rename) of the file it names.
    if (!read || ::fstat(fd.value, &after) != 0 ||
        to_file_stat(after) != observed || file_stat(path) != observed) {
        throw Error("dependency changed while hashing: " + path);
    }
    if (contents != nullptr) {
        *contents = std::move(text);
    }
    return {path, observed, link_fingerprint(path), hasher.finish()};
}

bool Manifest::contains_file(const std::string &path) const {
    return file_index_.contains(path);
}

const FileRecord *Manifest::find_file(const std::string &path) const {
    auto found = file_index_.find(path);
    return found == file_index_.end() ? nullptr : &files_[found->second];
}

std::string Manifest::serialize() const {
    metrics::Scope timed(metrics::Timer::ManifestSerialization);
    Strings entries{std::string(format_version), pack(extra)};
    entries.reserve(2 + files_.size() + dirs_.size() + probes_.size());
    for (const auto &f : files_) {
        entries.push_back(
            pack({"f", f.path, f.stat.encode(), f.link,
                  std::string(reinterpret_cast<const char *>(f.digest.data()),
                              f.digest.size())}));
    }
    for (const auto &d : dirs_) {
        entries.push_back(pack({"d", d.path, d.stat.encode(), d.link}));
    }
    for (const auto &p : probes_) {
        entries.push_back(
            pack({"p", p.path,
                  std::string(
                      1, static_cast<char>('0' + static_cast<int>(p.state)))}));
    }
    auto out = pack(entries);
    metrics::count(metrics::Counter::ManifestBytes, out.size());
    return out;
}

namespace {
// unpack() without copies: views into data.
std::vector<std::string_view> fields(std::string_view data) {
    std::vector<std::string_view> out;
    while (!data.empty()) {
        if (data.size() < 8) {
            throw Error("invalid metadata");
        }
        std::uint64_t n = 0;
        for (unsigned i = 0; i < 8; ++i) {
            n |= static_cast<std::uint64_t>(static_cast<unsigned char>(data[i]))
                 << (i * 8);
        }
        data.remove_prefix(8);
        if (n > data.size()) {
            throw Error("truncated metadata");
        }
        out.push_back(data.substr(0, n));
        data.remove_prefix(n);
    }
    return out;
}
} // namespace

Manifest Manifest::parse(std::string_view data) {
    if (data.size() > 64ULL * 1024 * 1024) {
        throw Error("metadata too large");
    }
    auto entries = fields(data);
    if (entries.size() < 2 || entries[0] != format_version) {
        throw Error("unknown cache format");
    }

    Manifest result;
    result.extra = unpack(entries[1]);
    result.dirs_indexed_ = false;
    for (std::size_t i = 2; i < entries.size(); ++i) {
        auto e = fields(entries[i]);
        if (e.size() == 5 && e[0] == "f" && e[4].size() == Digest{}.size()) {
            FileRecord record{std::string(e[1]),
                              FileStat::decode(e[2]),
                              std::string(e[3]),
                              {}};
            std::memcpy(record.digest.data(), e[4].data(), e[4].size());
            result.add_record(record);
        } else if (e.size() == 4 && e[0] == "d") {
            // Serialized manifests hold unique directories; the index is
            // only built if another directory is added later.
            result.dirs_.push_back(DirRecord{
                std::string(e[1]), FileStat::decode(e[2]), std::string(e[3])});
        } else if (e.size() == 3 && e[0] == "p" && e[2].size() == 1 &&
                   e[2][0] >= '0' && e[2][0] <= '2') {
            result.add_probe(
                {std::string(e[1]), static_cast<PathState>(e[2][0] - '0')});
        } else {
            throw Error("invalid manifest entry");
        }
    }
    return result;
}

bool Manifest::valid(std::string &reason, bool &refreshed,
                     const ExecutionPolicy &policy) {
    metrics::count(metrics::Counter::ManifestsValidated);
    metrics::Scope timed(metrics::Timer::ManifestValidation);
    refreshed = false;
    Resolver resolver;
    const std::size_t total = dirs_.size() + files_.size();
    auto path_of = [&](std::size_t i) -> const std::string & {
        return i < dirs_.size() ? dirs_[i].path : files_[i - dirs_.size()].path;
    };

    // Batch phase: lstat every recorded path concurrently. Workers stop
    // early once a directory is known to differ. Comparison and symlink
    // resolution stay sequential below, so the reported reason is
    // deterministic.
    if (policy.max_workers > 1 && total >= kParallelValidationThreshold) {
        std::vector<Lstat> results(total);
        std::atomic<bool> stale{false};
        const std::size_t chunks =
            (total + kValidationChunk - 1) / kValidationChunk;
        parallel_for(policy, chunks, [&](std::size_t chunk) {
            const auto end = std::min(total, (chunk + 1) * kValidationChunk);
            for (auto i = chunk * kValidationChunk; i < end; ++i) {
                if (stale.load(std::memory_order_relaxed)) {
                    return;
                }
                auto &r = results[i];
                r = probe(without_trailing_slashes(path_of(i)));
                if (i < dirs_.size() &&
                    !(r.exists && S_ISLNK(r.status.st_mode)) &&
                    (r.exists ? to_file_stat(r.status) : FileStat{}) !=
                        dirs_[i].stat) {
                    stale.store(true, std::memory_order_relaxed);
                }
            }
        });
        for (std::size_t i = 0; i < total; ++i) {
            if (results[i].probed) {
                resolver.seed(path_of(i), results[i]);
            }
        }
    }

    // Include lookup candidates: only their state matters.
    std::atomic<std::size_t> changed_probe{probes_.size()};
    auto check_probe = [&](std::size_t i) {
        if (path_state(probes_[i].path) != probes_[i].state) {
            auto now = changed_probe.load(std::memory_order_relaxed);
            while (i < now && !changed_probe.compare_exchange_weak(
                                  now, i, std::memory_order_relaxed)) {
            }
        }
    };
    if (policy.max_workers > 1 &&
        probes_.size() >= kParallelValidationThreshold) {
        const std::size_t chunks =
            (probes_.size() + kValidationChunk - 1) / kValidationChunk;
        parallel_for(policy, chunks, [&](std::size_t chunk) {
            const auto end =
                std::min(probes_.size(), (chunk + 1) * kValidationChunk);
            for (auto i = chunk * kValidationChunk; i < end; ++i) {
                if (changed_probe.load(std::memory_order_relaxed) <
                    probes_.size()) {
                    return;
                }
                check_probe(i);
            }
        });
    } else {
        for (std::size_t i = 0; i < probes_.size(); ++i) {
            check_probe(i);
            if (changed_probe.load() < probes_.size()) {
                break;
            }
        }
    }
    if (auto i = changed_probe.load(); i < probes_.size()) {
        reason = "include lookup changed: " + probes_[i].path;
        return false;
    }

    for (const auto &d : dirs_) {
        if (resolver.stat(d.path) != d.stat ||
            !resolver.canonical_equals(d.path, d.link)) {
            reason = "search directory changed: " + d.path;
            return false;
        }
    }

    for (auto &f : files_) {
        auto now = resolver.stat(f.path);
        if (!now.exists || !resolver.canonical_equals(f.path, f.link)) {
            reason = "dependency missing or symlink changed: " + f.path;
            return false;
        }
        if (now != f.stat) {
            auto digest = now.regular() ? hash_file(f.path) : std::nullopt;
            if (!digest || *digest != f.digest || file_stat(f.path) != now) {
                reason = "dependency changed: " + f.path;
                return false;
            }
            f.stat = now;
            refreshed = true;
        }
    }
    return true;
}

void Manifest::add_file(const fs::path &path, std::string *contents,
                        const Manifest *known) {
    auto p = cxx::absolute(path).string();
    if (contains_file(p)) {
        if (contents != nullptr) {
            *contents = read_file(p);
        }
        return;
    }

    if (contents == nullptr && known != nullptr) {
        // Identical metadata to an observation made (and validated) during
        // this invocation: the same trust as Manifest::valid(), which does
        // not reread unchanged files.
        if (const auto *k = known->find_file(p);
            k != nullptr && k->stat == file_stat(p)) {
            add_record(*k);
            return;
        }
    }
    add_record(inspect_file(p, contents));
}

void Manifest::add_record(const FileRecord &record) {
    if (auto found = file_index_.find(record.path);
        found != file_index_.end()) {
        for (std::size_t i = found->second; i < files_.size(); ++i) {
            if (files_[i] == record) {
                return;
            }
        }
    } else {
        file_index_.emplace(record.path, files_.size());
    }
    files_.push_back(record);
}

void Manifest::index_dirs() {
    if (!dirs_indexed_) {
        for (const auto &d : dirs_) {
            dir_paths_.insert(d.path);
        }
        dirs_indexed_ = true;
    }
}

void Manifest::add_record(const DirRecord &record) {
    index_dirs();
    if (dir_paths_.insert(record.path).second) {
        dirs_.push_back(record);
    }
}

void Manifest::add_directory(const fs::path &path) {
    index_dirs();
    auto p = cxx::absolute(path).string();
    if (!dir_paths_.contains(p)) {
        add_record(DirRecord{p, file_stat(p), link_fingerprint(p)});
    }
}

void Manifest::add_probe(const ProbeRecord &record) {
    if (probe_paths_.insert(record.path).second) {
        probes_.push_back(record);
    }
}

namespace {
std::int64_t timestamp_ns(const timespec &time) {
    return static_cast<std::int64_t>(time.tv_sec) * 1'000'000'000 +
           time.tv_nsec;
}

std::optional<std::pair<std::int64_t, std::int64_t>>
sample_wall_offset(timespec &realtime) {
    timespec before{}, after{};
    if (::clock_gettime(CLOCK_MONOTONIC, &before) != 0 ||
        ::clock_gettime(CLOCK_REALTIME, &realtime) != 0 ||
        ::clock_gettime(CLOCK_MONOTONIC, &after) != 0) {
        return std::nullopt;
    }
    return std::pair{timestamp_ns(realtime) - timestamp_ns(after),
                     timestamp_ns(realtime) - timestamp_ns(before)};
}
} // namespace

InputWindow InputWindow::open() {
    timespec first{};
    timespec opening{};
    if (::clock_gettime(CLOCK_REALTIME_COARSE, &first) != 0) {
        return {0, 0, {}, false};
    }
    auto offset = sample_wall_offset(opening);
    if (!offset) {
        return {0, 0, {}, false};
    }

    // A multigrain inode timestamp can exceed the current coarse clock,
    // and a delayed tick can advance that clock to a value still before
    // opening. Wait for a coarse reading strictly past the fine reading
    // so that earlier local writes precede the cutoff, and coarse stamps
    // assigned after reads begin can still meet it.
    timespec now = first;
    for (int i = 0; i < 1000; ++i) {
        if (now.tv_sec > opening.tv_sec ||
            (now.tv_sec == opening.tv_sec && now.tv_nsec > opening.tv_nsec)) {
            return {static_cast<std::int64_t>(now.tv_sec),
                    static_cast<std::uint32_t>(now.tv_nsec), offset};
        }
        timespec pause{0, 100'000};
        ::nanosleep(&pause, nullptr);
        if (::clock_gettime(CLOCK_REALTIME_COARSE, &now) != 0 ||
            timestamp_ns(now) < timestamp_ns(first)) {
            return {0, 0, {}, false};
        }
    }
    // If the coarse clock fails to catch up, keep the conservative bound.
    return {static_cast<std::int64_t>(first.tv_sec),
            static_cast<std::uint32_t>(first.tv_nsec), offset};
}

bool InputWindow::clock_stable() const {
    if (!clock_ok || !wall_offset) {
        return clock_ok;
    }
    timespec now{};
    auto offset = sample_wall_offset(now);
    // Allow rounding differences between the two clocks. A larger
    // nonoverlapping offset indicates a discontinuous wall-clock change.
    constexpr std::int64_t tolerance_ns = 1'000;
    return offset && offset->first <= wall_offset->second + tolerance_ns &&
           wall_offset->first <= offset->second + tolerance_ns;
}

bool InputWindow::touched(const FileStat &stat) const {
    auto at_or_after = [&](std::int64_t s, std::uint32_t ns) {
        return s > sec || (s == sec && ns >= nsec);
    };
    return at_or_after(stat.mtime_sec, stat.mtime_nsec) ||
           at_or_after(stat.ctime_sec, stat.ctime_nsec);
}

std::string Manifest::changed_in(const InputWindow &window,
                                 const fs::path &excluded,
                                 bool recorded) const {
    if (!window.clock_stable()) {
        return "wall clock changed or was unavailable";
    }
    for (const auto &f : files_) {
        if (!excluded.empty() && within(f.path, excluded)) {
            continue;
        }
        if (recorded) {
            if (window.touched(f.stat)) {
                return f.path;
            }
            continue;
        }
        auto now = file_stat(f.path);
        if (!now.exists || window.touched(now) || now != f.stat) {
            return f.path;
        }
    }
    for (const auto &d : dirs_) {
        if (!excluded.empty() && within(d.path, excluded)) {
            continue;
        }
        if (recorded ? window.touched(d.stat)
                     : window.touched(file_stat(d.path))) {
            return d.path;
        }
    }
    return {};
}

void Manifest::clear_files() {
    files_.clear();
    file_index_.clear();
}

void Manifest::clear_dirs() {
    dirs_.clear();
    dir_paths_.clear();
    dirs_indexed_ = true;
}

void Manifest::add_directories(const Strings &roots, const fs::path &excluded) {
    std::set<std::string> traversed;
    auto record = [&](const fs::path &p) {
        add_directory(p);
        if (dirs_.size() > kMaxSearchDirectories) {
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
        metrics::count(metrics::Counter::DirectoriesEnumerated);
        for (const auto &entry : fs::directory_iterator(path)) {
            metrics::count(metrics::Counter::DirectoryEntries);
            // Workspace artifact stores are build outputs, not search
            // inputs: observing them would invalidate on every publication.
            if (entry.path().filename() == ArtifactStore::workspace_directory) {
                continue;
            }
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
    metrics::Scope timed(metrics::Timer::DepfileParsing);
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

namespace {
// Splicing is removed before looking for tokens.
std::string unspliced(std::string_view contents) {
    std::string normalized;
    normalized.reserve(contents.size());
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
    return normalized;
}

// Names whose expansion is not determined by the files a compilation
// read: the clock, and lookups whose negative answer a depfile omits.
constexpr std::array<std::string_view, 3> kClockNames{"__TIME__", "__DATE__",
                                                      "__TIMESTAMP__"};
constexpr std::array<std::string_view, 3> kLookupNames{
    "__has_include", "__has_include_next", "__has_embed"};

// A pasted identifier begins with its leftmost operand, an identifier
// spelled somewhere: only a proper prefix of a name can start one.
bool special_prefix(std::string_view identifier) {
    auto prefix_of = [&](std::string_view name) {
        return identifier.size() < name.size() && name.starts_with(identifier);
    };
    return std::ranges::any_of(kClockNames, prefix_of) ||
           std::ranges::any_of(kLookupNames, prefix_of);
}

bool identifier_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}
} // namespace

void PreprocessingHazards::add(std::string_view contents, bool system,
                               std::string_view path) {
    // A conservative cacheability filter, not a preprocessor: false
    // positives only disable caching.
    if (!reason_.empty()) {
        return;
    }
    const auto normalized = unspliced(contents);
    const std::string where =
        path.empty() ? std::string() : ": " + std::string(path);
    for (auto token : kClockNames) {
        if (normalized.find(token) != std::string::npos) {
            reason_ = "volatile (" + std::string(token) + ")" + where;
            return;
        }
    }
    // System headers are trusted for the rest, as before.
    if (system) {
        return;
    }
    for (std::string_view token :
         {"__has_include", "__has_embed", "#embed", "%:embed", ".incbin"}) {
        if (normalized.find(token) != std::string::npos) {
            reason_ = "opaque lookup (" + std::string(token) + ")" + where;
            return;
        }
    }
    if (pasting_.empty() && (normalized.find("##") != std::string::npos ||
                             normalized.find("%:%:") != std::string::npos)) {
        pasting_ = std::string(path.empty() ? "<source>" : path);
    }
    if (prefix_.empty()) {
        for (std::size_t i = 0; i < normalized.size();) {
            if (!identifier_char(normalized[i])) {
                ++i;
                continue;
            }
            auto end = i;
            while (end < normalized.size() &&
                   identifier_char(normalized[end])) {
                ++end;
            }
            auto identifier = std::string_view(normalized).substr(i, end - i);
            if (special_prefix(identifier)) {
                prefix_ = std::string(identifier) + " in " +
                          std::string(path.empty() ? "<source>" : path);
                break;
            }
            i = end;
        }
    }
    // Token pasting (GLM's __CASSERT__##__LINE__) can only form one of the
    // names above from an identifier spelling the start of it.
    if (!pasting_.empty() && !prefix_.empty()) {
        reason_ = "opaque token pasting (" + pasting_ +
                  ") with an identifier that could start a clock or lookup "
                  "name (" +
                  prefix_ + ")";
    }
}

bool volatile_source(std::string_view contents, bool system) {
    PreprocessingHazards hazards;
    hazards.add(contents, system, {});
    return hazards.found();
}

Strings DependencyScanner::compile_arguments(const fs::path &depfile,
                                             std::string_view target) {
    return {"-MD", "-MF", depfile.string(), "-MT", std::string(target)};
}

Strings DependencyScanner::link_arguments(const fs::path &depfile) {
    return {"-Xlinker", "--dependency-file=" + depfile.string()};
}

Strings DependencyScanner::read(const fs::path &depfile) {
    return dependencies(read_file(depfile));
}

Strings CompilerInvocation::arguments() const {
    Strings out = driver;
    append(out, flags);
    append(out, inputs);
    append(out, dependencies);
    append(out, link);
    if (!output.empty()) {
        append(out, {"-o", output.string()});
    }
    return out;
}

} // namespace cxx
