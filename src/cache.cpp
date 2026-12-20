#include "internal.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <fcntl.h>
#include <iostream>
#include <optional>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace cxx {
Cache::Cache() : Cache(fs::path{}) {}

Cache::Cache(const fs::path &directory) {
    if (directory.empty()) {
        auto parent = xdg("XDG_CACHE_HOME", ".cache");
        if (!fs::exists(parent)) {
            fs::create_directories(parent.parent_path());
            if (::mkdir(parent.c_str(), 0777) != 0 && errno != EEXIST) {
                throw Error("cannot create cache parent");
            }
        }
        root = cxx::absolute(parent / "cxx_execute");
    } else {
        root = cxx::absolute(directory);
        // A trailing slash would make lstat follow a final symlink.
        if (root != root.root_path() && !root.has_filename()) {
            root = root.parent_path();
        }
        auto existing = root.parent_path();
        while (!existing.empty() && !fs::exists(existing)) {
            existing = existing.parent_path();
        }
        if (!existing.empty()) {
            require_safe_ancestors(fs::canonical(existing));
            fs::create_directories(root.parent_path());
        }
    }

    private_dir(root);
    // Resolve trusted ancestor symlinks once, then keep all internal paths
    // beneath this root.
    root = fs::canonical(root);
    require_safe_ancestors(root.parent_path());

    if (!directory.empty()) {
        auto initialization = Lock::directory(root, true);
        const auto marker = root / ".cxx-execute-cache-v1";
        struct stat status{};
        if (::lstat(marker.c_str(), &status) != 0) {
            if (errno != ENOENT || !fs::is_empty(root)) {
                throw Error("configured cache directory must be empty or "
                            "already initialized: " + root.string());
            }
        }
        private_dir(marker);
    }

    for (const auto *name :
         {"pch", "binaries", "metadata", "temporary", "locks"}) {
        private_dir(root / name);
    }
}

fs::path Cache::lock_path(std::string_view key) const {
    return root / "locks" / (std::string(key) + ".lock");
}

void Cache::stats() const {
    std::uint64_t total = 0;
    for (const auto *name : {"pch", "binaries", "metadata", "temporary",
                             "locks", "artifacts", "profiles"}) {
        if (!fs::is_directory(root / name)) {
            continue;
        }
        std::uint64_t size = 0;
        std::uint64_t count = 0;
        for (const auto &entry :
             fs::recursive_directory_iterator(root / name)) {
            std::error_code ec;
            if (!entry.is_symlink() && entry.is_regular_file(ec)) {
                auto n = entry.file_size(ec);
                if (!ec) {
                    size += n;
                    ++count;
                }
            }
        }
        total += size;
        std::cout << name << ": " << count << " files, " << size << " bytes\n";
    }
    std::cout << "Total: " << total << " bytes\n";
}

void Cache::clean(std::uint64_t limit, bool all, Log &log) const try {
    Lock collector(lock_path("gc"), true, false);
    if (!collector.acquired) {
        return;
    }

    struct Entry {
        fs::path path;
        std::string key;
        std::uint64_t size;
        fs::file_time_type time;
        bool binary;
        std::string lock_name;
        std::optional<StoredArtifact> artifact; // in the global store
    };

    std::vector<Entry> entries;
    std::uint64_t total = 0;
    for (const auto *category : {"binaries", "pch", "metadata", "temporary"}) {
        for (const auto &entry : fs::directory_iterator(root / category)) {
            metrics::count(metrics::Counter::CacheEntriesInspected);
            if (entry.is_symlink()) {
                continue;
            }

            std::uint64_t size = 0;
            std::error_code ec;
            if (entry.is_directory()) {
                for (const auto &file :
                     fs::recursive_directory_iterator(entry.path())) {
                    metrics::count(metrics::Counter::CacheEntriesInspected);
                    if (!file.is_symlink() && file.is_regular_file(ec)) {
                        auto n = file.file_size(ec);
                        if (!ec) {
                            size += n;
                        }
                    }
                }
            } else if (entry.is_regular_file()) {
                size = entry.file_size();
            } else {
                continue;
            }

            auto key = entry.path().filename().string();
            bool binary = std::string_view(category) == "binaries";
            std::string lock_name;
            if (std::string_view(category) == "metadata") {
                // atomic_write() temporaries ("<key>.tmp-XXXXXX") belong to
                // the writer, which holds <key>'s lock until publication:
                // collect them under that lock, so only abandoned ones go.
                if (auto suffix = key.find(".tmp-");
                    suffix != std::string::npos) {
                    lock_name = key.substr(0, suffix);
                    entries.push_back({entry.path(), key, size,
                                       entry.last_write_time(), false,
                                       lock_name, std::nullopt});
                    total += size;
                    continue;
                }
                if (key.starts_with("bin-") &&
                    fs::exists(root / "binaries" / (key.substr(4) + ".bin"))) {
                    total += size;
                    continue; // Removed together with its executable under the
                              // binary lock.
                }
                if (!key.starts_with("bin-") && !key.starts_with("compiler-") &&
                    !key.starts_with("direct-") &&
                    !key.starts_with("exists-")) {
                    continue;
                }
                lock_name = key;
            } else if (std::string_view(category) == "temporary") {
                lock_name = "temporary";
            }
            if (binary && key.ends_with(".bin")) {
                key.resize(key.size() - 4);
            } else if (binary) {
                continue;
            }
            if (lock_name.empty()) {
                lock_name = (binary ? "bin-" : "pch-") + key;
            }
            entries.push_back({entry.path(), key, size, entry.last_write_time(),
                               binary, lock_name, std::nullopt});
            total += size;
        }
    }

    // Objects, module interfaces, scans...: least recently published first,
    // with the rest; leased ones (in use by a build) stay.
    const auto store = ArtifactStore::global(*this);
    for (auto &stored : store.stored()) {
        total += stored.size;
        entries.push_back({stored.metadata,
                           stored.lock_name,
                           stored.size,
                           stored.time,
                           false,
                           {},
                           std::move(stored)});
    }

    std::ranges::sort(
        entries, [](const auto &a, const auto &b) { return a.time < b.time; });
    for (const auto &entry : entries) {
        if (!all && total <= limit) {
            break;
        }
        if (entry.artifact) {
            if (store.evict(*entry.artifact)) {
                total -= std::min(total, entry.size);
                log.message("Cache eviction: " + entry.key);
            }
            continue;
        }

        Fd temporary_lease;
        if (entry.lock_name == "temporary") {
            temporary_lease = Fd(::open((entry.path / ".lease").c_str(),
                                        O_RDWR | O_CLOEXEC | O_NOFOLLOW));
            if (temporary_lease.value < 0 ||
                ::flock(temporary_lease.value, LOCK_EX | LOCK_NB) != 0) {
                continue;
            }
        }

        Lock lock(lock_path(entry.lock_name), true, false);
        if (!lock.acquired) {
            continue;
        }

        Fd probe;
        if (entry.binary) {
            probe = Fd(
                ::open(entry.path.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW));
            if (probe.value < 0) {
                continue; // ETXTBSY means an executable is running.
            }
        }

        std::error_code ec;
        fs::remove_all(entry.path, ec);
        if (!ec) {
            total -= entry.size;
            if (entry.binary) {
                auto metadata = root / "metadata" / ("bin-" + entry.key);
                auto bytes = fs::file_size(metadata, ec);
                if (!ec) {
                    total -= std::min(total, bytes);
                }
                fs::remove(metadata, ec);
            }
            log.message("Cache eviction: " + entry.key);
        }
    }
    ArtifactStore::global(*this).collect_temporaries();
    if (all) {
        // Everything goes, the collection state and profiles too.
        Lock state(lock_path("collection"));
        std::error_code ec;
        fs::remove(root / "metadata" / "collection", ec);
        fs::remove_all(root / "profiles", ec);
    }
} catch (const fs::filesystem_error &error) {
    if (error.code() != std::errc::no_such_file_or_directory &&
        error.code() != std::errc::not_a_directory) {
        throw;
    }
    // Concurrent jobs can remove temporary files while collection enumerates
    // them. Collection is best-effort; their compilation must remain usable.
    log.message("Cache cleanup: concurrent removal; collection deferred");
}

namespace {
std::atomic<std::uint64_t> published{0};

// "<version> <bytes since the last full collection> <its time, seconds
// since the epoch>"
constexpr std::string_view kCollectionVersion = "1";

struct CollectionState {
    std::uint64_t bytes = 0;
    std::int64_t time = 0;
};

std::optional<CollectionState> parse_collection(std::string_view text) {
    CollectionState state;
    auto field = [&](auto &value) {
        while (!text.empty() && text.front() == ' ') {
            text.remove_prefix(1);
        }
        auto [end, error] =
            std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc{} || end == text.data()) {
            return false;
        }
        text.remove_prefix(static_cast<std::size_t>(end - text.data()));
        return true;
    };
    if (!text.starts_with(kCollectionVersion)) {
        return std::nullopt;
    }
    text.remove_prefix(kCollectionVersion.size());
    if (text.empty() || text.front() != ' ' || !field(state.bytes) ||
        !field(state.time) || text != "\n") {
        return std::nullopt;
    }
    return state;
}

std::string serialize_collection(const CollectionState &state) {
    return std::string(kCollectionVersion) + " " + std::to_string(state.bytes) +
           " " + std::to_string(state.time) + "\n";
}

// Replaces the state without fsync: it is a hint, and a state lost or torn
// by a crash is invalid, which only makes the next build collect.
void write_collection(const fs::path &path, const CollectionState &state) {
    const auto text = serialize_collection(state);
    std::string pattern = path.string() + ".tmp-XXXXXX";
    Fd fd(::mkostemp(pattern.data(), O_CLOEXEC));
    if (fd.value < 0) {
        throw Error("cannot create collection state");
    }
    if (::write(fd.value, text.data(), text.size()) !=
            static_cast<ssize_t>(text.size()) ||
        ::rename(pattern.c_str(), path.c_str()) != 0) {
        ::unlink(pattern.c_str());
        throw Error("cannot write collection state");
    }
}
} // namespace

void note_publication(std::uint64_t bytes) {
    published.fetch_add(bytes, std::memory_order_relaxed);
}

void Cache::collect(std::uint64_t limit, Log &log) const {
    // In metadata/: an abandoned temporary of it is collected (under the
    // same lock name), the state itself never.
    const auto path = root / "metadata" / "collection";
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    std::string reason;
    {
        // Held only to read and replace the state, never while collecting.
        Lock lock(lock_path("collection"));
        std::optional<CollectionState> state;
        if (safe_file(path)) {
            try {
                state = parse_collection(read_file(path));
            } catch (const Error &) {
            }
        }
        const auto added = published.exchange(0, std::memory_order_relaxed);
        if (!state) {
            reason = "no valid collection state";
        } else if (state->bytes + added >= limit / kCollectionShare) {
            reason = std::to_string(state->bytes + added) +
                     " bytes published since the last collection";
        } else if (now - state->time >= kCollectionInterval.count() ||
                   state->time > now + 60 * 60) {
            reason = "last collection " + std::to_string(now - state->time) +
                     " s ago";
        }
        if (reason.empty()) {
            if (added != 0) {
                write_collection(path, {state->bytes + added, state->time});
            }
            log.message("Cache collection: deferred (" +
                        std::to_string(state->bytes + added) + " of " +
                        std::to_string(limit / kCollectionShare) +
                        " bytes, last " + std::to_string(now - state->time) +
                        " s ago)");
            return;
        }
        // Claimed before collecting: concurrent builds defer to this one.
        write_collection(path, {0, now});
    }
    log.message("Cache collection: " + reason);
    clean(limit, false, log);
}

} // namespace cxx
