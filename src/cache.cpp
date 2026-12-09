#include "internal.hpp"
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <iostream>
#include <optional>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace cxx {
Cache::Cache() {
    auto parent = xdg("XDG_CACHE_HOME", ".cache");
    if (!fs::exists(parent)) {
        fs::create_directories(parent.parent_path());
        if (::mkdir(parent.c_str(), 0700) != 0 && errno != EEXIST) {
            throw Error("cannot create cache parent");
        }
    }

    root = cxx::absolute(parent / "cxx_execute");
    private_dir(root);

    // Resolve trusted ancestor symlinks once, then keep all internal paths
    // beneath this root.
    root = fs::canonical(root);
    require_safe_ancestors(root.parent_path());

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
    for (const auto *name :
         {"pch", "binaries", "metadata", "temporary", "locks", "artifacts"}) {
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
} catch (const fs::filesystem_error &error) {
    if (error.code() != std::errc::no_such_file_or_directory &&
        error.code() != std::errc::not_a_directory) {
        throw;
    }
    // Concurrent jobs can remove temporary files while collection enumerates
    // them. Collection is best-effort; their compilation must remain usable.
    log.message("Cache cleanup: concurrent removal; collection deferred");
}

} // namespace cxx
