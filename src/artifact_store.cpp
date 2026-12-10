#include "internal.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace cxx {
namespace {
constexpr std::array kinds = {
    ArtifactKind::PrecompiledHeader, ArtifactKind::ModuleInterface,
    ArtifactKind::HeaderUnit,        ArtifactKind::ObjectFile,
    ArtifactKind::Executable,        ArtifactKind::DependencyManifest,
    ArtifactKind::DependencyScan,    ArtifactKind::PackageResolution,
    ArtifactKind::ModuleIndex,
};

constexpr std::array store_directories = {
    "objects", "modules",  "pch",       "deps",
    "bin",     "metadata", "temporary", "locks",
};
constexpr std::string_view workspace_marker = ".store-version";
constexpr std::string_view workspace_version = "cxx_execute workspace 1\n";
constexpr std::string_view workspace_ignore =
    "# Build artifacts of cxx_execute; safe to delete.\n*\n";

bool private_directory(const fs::path &path) {
    struct stat s{};
    return ::lstat(path.c_str(), &s) == 0 && S_ISDIR(s.st_mode) &&
           s.st_uid == ::geteuid() && (s.st_mode & 0077) == 0;
}

bool marked_workspace(const fs::path &root) {
    const auto marker = root / workspace_marker;
    return private_directory(root) && safe_file(marker) &&
           read_file(marker) == workspace_version;
}

bool legacy_workspace(const fs::path &root) {
    struct stat st{};
    const auto ignore = root / ".gitignore";
    return private_directory(root) &&
           ::lstat((root / workspace_marker).c_str(), &st) != 0 &&
           errno == ENOENT && safe_file(ignore) &&
           read_file(ignore) == workspace_ignore &&
           std::ranges::all_of(store_directories, [&](const char *dir) {
               return private_directory(root / dir);
           });
}

std::string_view kind_directory(ArtifactKind kind) {
    switch (kind) {
    case ArtifactKind::PrecompiledHeader:
        return "pch";
    case ArtifactKind::ModuleInterface:
    case ArtifactKind::HeaderUnit:
        return "modules";
    case ArtifactKind::ObjectFile:
        return "objects";
    case ArtifactKind::Executable:
        return "bin";
    case ArtifactKind::DependencyManifest:
    case ArtifactKind::DependencyScan:
    case ArtifactKind::PackageResolution:
    case ArtifactKind::ModuleIndex:
        return "deps";
    }
    throw Error("invalid artifact kind");
}

std::string_view kind_extension(ArtifactKind kind) {
    switch (kind) {
    case ArtifactKind::PrecompiledHeader:
        return ".pch";
    case ArtifactKind::ModuleInterface:
    case ArtifactKind::HeaderUnit:
        return ".bmi";
    case ArtifactKind::ObjectFile:
        return ".o";
    case ArtifactKind::Executable:
        return "";
    case ArtifactKind::DependencyManifest:
        return ".d";
    case ArtifactKind::DependencyScan:
    case ArtifactKind::PackageResolution:
    case ArtifactKind::ModuleIndex:
        return ".json";
    }
    throw Error("invalid artifact kind");
}

// Identities become file names: only lowercase SHA-256 hex is accepted, so
// no stored or supplied key can name another path.
std::string checked_key(const std::string &key) {
    if (key.size() != 64 || !std::ranges::all_of(key, [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        })) {
        throw Error("invalid artifact key");
    }
    return key;
}

std::string toolchain_directory(const std::string &toolchain) {
    return checked_key(toolchain).substr(0, 16);
}

std::string entry_name(ArtifactKind kind, const std::string &identity) {
    return std::string(artifact_kind_name(kind)) + "-" + checked_key(identity);
}

// "<entry>.superseded-<file>" in the metadata directory: a generation
// replaced while leased, evicted once its lease ends.
constexpr std::string_view superseded_marker = ".superseded-";

bool lower_hex(std::string_view text) {
    return std::ranges::all_of(text, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

void fsync_directory(const fs::path &directory) {
    Fd fd(::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (fd.value >= 0) {
        ::fsync(fd.value);
    }
}

// Abandoned "<name>.tmp-XXXXXX" files: their writer held <name>'s lock
// until publication, so an unlocked name means the writer is gone.
void collect_abandoned(const fs::path &directory, const fs::path &locks) {
    std::error_code ec;
    for (fs::directory_iterator it(directory, ec), end; !ec && it != end;
         it.increment(ec)) {
        auto name = it->path().filename().string();
        auto suffix = name.find(".tmp-");
        if (suffix == std::string::npos || it->is_symlink(ec)) {
            continue;
        }
        Lock lock(locks / (name.substr(0, suffix) + ".lock"), true, false);
        if (lock.acquired) {
            fs::remove_all(it->path(), ec);
        }
    }
}
} // namespace

std::string_view artifact_kind_name(ArtifactKind kind) {
    switch (kind) {
    case ArtifactKind::PrecompiledHeader:
        return "pch";
    case ArtifactKind::ModuleInterface:
        return "module";
    case ArtifactKind::HeaderUnit:
        return "header-unit";
    case ArtifactKind::ObjectFile:
        return "object";
    case ArtifactKind::Executable:
        return "executable";
    case ArtifactKind::DependencyManifest:
        return "depfile";
    case ArtifactKind::DependencyScan:
        return "scan";
    case ArtifactKind::PackageResolution:
        return "packages";
    case ArtifactKind::ModuleIndex:
        return "module-index";
    }
    throw Error("invalid artifact kind");
}

std::string artifact_identity(ArtifactKind kind, std::string_view toolchain,
                              const Strings &flags, std::string_view input_key,
                              const Strings &requires_artifacts) {
    return hash(
        pack({std::string(format_version), "artifact-1",
              std::string(artifact_kind_name(kind)), std::string(toolchain),
              pack(flags), std::string(input_key), pack(requires_artifacts)}));
}

std::string Artifact::serialize() const {
    return pack({std::string(format_version), "artifact-1",
                 std::string(1, static_cast<char>(kind)), identity, toolchain,
                 pack(flags), pack(requires_artifacts),
                 std::string(1, static_cast<char>(validation)), path.string(),
                 inputs.serialize()});
}

Artifact Artifact::parse(std::string_view data) {
    auto fields = unpack(data);
    if (fields.size() != 10 || fields[0] != format_version ||
        fields[1] != "artifact-1" || fields[2].size() != 1 ||
        fields[7].size() != 1) {
        throw Error("invalid artifact record");
    }
    auto kind = static_cast<std::uint8_t>(fields[2][0]);
    auto validation = static_cast<std::uint8_t>(fields[7][0]);
    if (kind >= kinds.size() ||
        validation > static_cast<std::uint8_t>(ValidationPolicy::External)) {
        throw Error("invalid artifact record");
    }
    Artifact out;
    out.kind = kinds[kind];
    out.identity = checked_key(fields[3]);
    out.toolchain = checked_key(fields[4]);
    out.flags = unpack(fields[5]);
    out.requires_artifacts = unpack(fields[6]);
    out.validation = static_cast<ValidationPolicy>(validation);
    out.path = fields[8];
    out.inputs = Manifest::parse(fields[9]);
    return out;
}

ArtifactStore ArtifactStore::global(const Cache &cache) {
    ArtifactStore store;
    store.root_ = cache.root / "artifacts";
    store.global_ = true;
    return store;
}

ArtifactStore ArtifactStore::workspace(const fs::path &workspace_root) {
    ArtifactStore store;
    store.root_ = cxx::absolute(workspace_root) / workspace_directory;
    return store;
}

bool ArtifactStore::exists() const {
    struct stat s{};
    return ::lstat(root_.c_str(), &s) == 0;
}

void ArtifactStore::ensure() { auto lock = lock_store(true); }

Lock ArtifactStore::lock_store(bool create) const {
    if (global_) {
        if (create) {
            initialize();
        }
        return Lock(root_ / "locks" / "store.lock", false);
    }
    const auto workspace = fs::canonical(root_.parent_path());
    require_safe_ancestors(workspace);
    for (;;) {
        auto shared = Lock::directory(workspace, false);
        if (!create && !exists()) {
            return shared;
        }
        if (marked_workspace(root_)) {
            if (create) {
                initialize();
            }
            return shared;
        }
        shared.fd = Fd();
        // Another builder may initialize the store between locks, then hold
        // a shared lease until our publication completes. Recheck under a
        // shared lock instead of waiting for that lease to end.
        auto exclusive = Lock::directory(workspace, true, false);
        if (!exclusive.acquired) {
            continue;
        }
        if (!create && !exists()) {
            continue;
        }
        if (marked_workspace(root_)) {
            continue;
        }
        if (exists() && !legacy_workspace(root_)) {
            throw Error("not a cxx_execute workspace store: " + root_.string());
        }
        initialize();
        atomic_write(root_ / workspace_marker, workspace_version);
    }
}

void ArtifactStore::initialize() const {
    if (!global_) {
        auto workspace = root_.parent_path();
        struct stat s{};
        if (::stat(workspace.c_str(), &s) != 0 || !S_ISDIR(s.st_mode)) {
            throw Error("workspace is not a directory: " + workspace.string());
        }
        // Another user able to rename entries of the workspace could swap
        // the store for a symlink after it is checked.
        require_safe_ancestors(fs::canonical(workspace));
    }
    private_dir(root_);
    for (const auto *name : store_directories) {
        private_dir(root_ / name);
    }
    if (global_) {
        return;
    }

    auto ignore = root_ / ".gitignore";
    Fd fd(::open(ignore.c_str(),
                 O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (fd.value >= 0) {
        if (::write(fd.value, workspace_ignore.data(),
                    workspace_ignore.size()) !=
            static_cast<ssize_t>(workspace_ignore.size())) {
            throw Error("cannot write " + ignore.string());
        }
    } else if (errno != EEXIST || !safe_file(ignore)) {
        throw Error("unsafe workspace store file: " + ignore.string());
    }
}

fs::path ArtifactStore::path_of(const Artifact &artifact) const {
    return root_ / kind_directory(artifact.kind) /
           toolchain_directory(artifact.toolchain) /
           (checked_key(artifact.identity) +
            std::string(kind_extension(artifact.kind)));
}

fs::path ArtifactStore::generation_path(const Artifact &artifact,
                                        const Digest &digest) const {
    return path_of(artifact).parent_path() /
           (checked_key(artifact.identity) + "-" + hex(digest).substr(0, 16) +
            std::string(kind_extension(artifact.kind)));
}

bool ArtifactStore::owns(const Artifact &artifact) const {
    // path_of() itself: artifacts published before generations.
    const auto base = path_of(artifact);
    if (artifact.path == base) {
        return true;
    }
    if (artifact.path.parent_path() != base.parent_path()) {
        return false;
    }
    const auto name = artifact.path.filename().string();
    const auto prefix = artifact.identity + "-";
    const auto extension = kind_extension(artifact.kind);
    if (!name.starts_with(prefix) || !name.ends_with(extension) ||
        name.size() != prefix.size() + 16 + extension.size()) {
        return false;
    }
    return lower_hex(std::string_view(name).substr(prefix.size(), 16));
}

std::optional<fs::path>
ArtifactStore::superseded_path(const fs::path &marker,
                               const std::string &name) const {
    // The marker names the file; its contents repeat the path, which must
    // be that generation of this entry inside the store.
    const auto at = name.find(superseded_marker);
    const auto file = name.substr(at + superseded_marker.size());
    try {
        fs::path stale = read_file(marker);
        if (at < 64 || stale.filename() != file || !within(stale, root_) ||
            !file.starts_with(name.substr(at - 64, 64) + "-") ||
            !safe_file(stale)) {
            return std::nullopt;
        }
        return stale;
    } catch (const Error &) {
        return std::nullopt;
    }
}

fs::path ArtifactStore::lock_path(const Artifact &artifact) const {
    return root_ / "locks" /
           (entry_name(artifact.kind, artifact.identity) + ".lock");
}

fs::path ArtifactStore::metadata_path(ArtifactKind kind,
                                      const std::string &toolchain,
                                      const std::string &identity) const {
    return root_ / "metadata" / toolchain_directory(toolchain) /
           entry_name(kind, identity);
}

namespace {
fs::path lease_path(const fs::path &root, const std::string &entry) {
    return root / "locks" / (entry + ".lease");
}
} // namespace

ArtifactLease
ArtifactStore::publish(Artifact &artifact,
                       const std::function<void(const fs::path &)> &produce) {
    metrics::count(metrics::Counter::ArtifactsPublished);
    metrics::Scope timed(metrics::Timer::Publication);
    ArtifactLease lease;
    // Shared: publications and leases proceed concurrently; remove()
    // excludes them.
    lease.store = std::make_unique<Lock>(lock_store(true));
    Lock lock(lock_path(artifact));

    const auto directory = path_of(artifact).parent_path();
    const auto entry = entry_name(artifact.kind, artifact.identity);
    const auto metadata =
        metadata_path(artifact.kind, artifact.toolchain, artifact.identity);
    private_dir(directory.parent_path());
    private_dir(directory);
    private_dir(metadata.parent_path());

    // The generation this publication supersedes, if any.
    fs::path previous;
    if (safe_file(metadata)) {
        try {
            auto old = Artifact::parse(read_file(metadata));
            if (old.kind == artifact.kind &&
                old.identity == artifact.identity &&
                old.toolchain == artifact.toolchain && owns(old)) {
                previous = old.path;
            }
        } catch (const Error &) {
        }
    }

    // A private directory per publication: produce() receives a path that
    // does not exist yet, as a compiler's -o would.
    std::string temporary =
        (root_ / "temporary" / (entry + ".tmp-XXXXXX")).string();
    if (::mkdtemp(temporary.data()) == nullptr) {
        throw Error("cannot create artifact temporary: " +
                    std::string(std::strerror(errno)));
    }
    const auto produced = fs::path(temporary) / "artifact";
    fs::path destination;
    FileRecord record;
    try {
        produce(produced);
        Fd fd(::open(produced.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        struct stat s{};
        if (fd.value < 0 || ::fstat(fd.value, &s) != 0 || !S_ISREG(s.st_mode) ||
            ::fsync(fd.value) != 0) {
            throw Error("artifact was not produced: " + entry);
        }
        // Each generation is a file of its own, named by its contents: a
        // leased one is never replaced (same name, same bytes).
        record = inspect_file(produced.string(), nullptr);
        destination = generation_path(artifact, record.digest);
        if (::rename(produced.c_str(), destination.c_str()) != 0) {
            throw Error("artifact publication failed: " + destination.string());
        }
    } catch (...) {
        std::error_code ec;
        fs::remove_all(temporary, ec);
        throw;
    }
    std::error_code ec;
    fs::remove_all(temporary, ec);
    fsync_directory(destination.parent_path());

    artifact.path = destination;
    record.path = destination.string();
    record.stat = file_stat(destination); // rename may update ctime
    if (global_) {
        note_publication(record.stat.size);
    }
    record.link = link_fingerprint(destination);
    artifact.inputs.add_record(record);
    atomic_write(metadata, artifact.serialize());
    // A content-addressed path can become current again.
    fs::remove(metadata.parent_path() /
                   (entry + std::string(superseded_marker) +
                    destination.filename().string()),
               ec);

    // The superseded generation goes now unless a consumer leases it; then
    // a marker lists it for eviction once the lease ends. New leases read
    // the metadata just written.
    if (!previous.empty() && previous != destination) {
        Lock unused(lease_path(root_, entry), true, false);
        if (unused.acquired) {
            fs::remove(previous, ec);
        } else {
            auto marker = metadata.parent_path() /
                          (entry + std::string(superseded_marker) +
                           previous.filename().string());
            Fd out(::open(marker.c_str(),
                          O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,
                          0600));
            const auto text = previous.string();
            if (out.value < 0 || ::write(out.value, text.data(), text.size()) !=
                                     static_cast<ssize_t>(text.size())) {
                fs::remove(marker, ec);
            }
        }
    }
    lease.entry = std::make_unique<Lock>(lease_path(root_, entry), false);
    lease.artifact = artifact;
    return lease;
}

std::optional<ArtifactLease>
ArtifactStore::acquire(ArtifactKind kind, const std::string &toolchain,
                       const std::string &identity,
                       const ExecutionPolicy &policy,
                       ValidationPolicy required) const {
    ArtifactLease lease;
    if (!global_ && exists()) {
        lease.store = std::make_unique<Lock>(lock_store());
    }
    struct stat s{};
    if (::lstat((root_ / "locks").c_str(), &s) != 0 || !S_ISDIR(s.st_mode) ||
        s.st_uid != ::geteuid()) {
        return std::nullopt;
    }
    if (!lease.store) {
        if (!global_) {
            return std::nullopt;
        }
        lease.store = std::make_unique<Lock>(lock_store());
    }
    lease.entry = std::make_unique<Lock>(
        lease_path(root_, entry_name(kind, identity)), false);
    auto found = lookup(kind, toolchain, identity, policy, required);
    if (!found) {
        return std::nullopt;
    }
    lease.artifact = std::move(*found);
    return lease;
}

std::vector<StoredArtifact> ArtifactStore::stored() const {
    std::vector<StoredArtifact> out;
    if (!exists()) {
        return out;
    }
    std::error_code ec;
    for (fs::directory_iterator toolchains(root_ / "metadata", ec), end;
         !ec && toolchains != end; toolchains.increment(ec)) {
        if (toolchains->is_symlink(ec) || !toolchains->is_directory(ec)) {
            continue;
        }
        std::error_code inner;
        for (fs::directory_iterator it(toolchains->path(), inner), stop;
             !inner && it != stop; it.increment(inner)) {
            metrics::count(metrics::Counter::CacheEntriesInspected);
            auto name = it->path().filename().string();
            if (name.find(".tmp-") != std::string::npos ||
                it->is_symlink(inner) || !it->is_regular_file(inner)) {
                continue;
            }
            StoredArtifact entry;
            entry.metadata = it->path();
            entry.lock_name = name;
            entry.metadata_stat = file_stat(entry.metadata);
            if (!entry.metadata_stat.exists) {
                continue;
            }
            entry.time = it->last_write_time(inner);
            entry.size = entry.metadata_stat.size;
            if (auto marker = name.find(superseded_marker);
                marker != std::string::npos) {
                // A superseded generation: evicted under its entry's locks.
                entry.lock_name = name.substr(0, marker);
                if (auto stale = superseded_path(it->path(), name)) {
                    entry.path = *stale;
                    std::error_code size_error;
                    auto bytes = fs::file_size(entry.path, size_error);
                    if (!size_error) {
                        entry.size += bytes;
                    }
                }
                out.push_back(std::move(entry));
                continue;
            }
            try {
                auto artifact = Artifact::parse(read_file(it->path()));
                if (owns(artifact) &&
                    entry_name(artifact.kind, artifact.identity) == name) {
                    entry.path = artifact.path;
                    std::error_code size_error;
                    auto bytes = fs::file_size(entry.path, size_error);
                    if (!size_error) {
                        entry.size += bytes;
                    }
                }
            } catch (const Error &) {
            }
            out.push_back(std::move(entry));
        }
    }
    return out;
}

bool ArtifactStore::evict(const StoredArtifact &entry) const {
    if (entry.lock_name.find('/') != std::string::npos ||
        entry.metadata.parent_path().parent_path() != root_ / "metadata" ||
        (!entry.path.empty() && !within(entry.path, root_))) {
        return false;
    }
    std::optional<Lock> workspace;
    if (!global_) {
        workspace.emplace(lock_store());
        if (!exists()) {
            return false;
        }
    }
    Lock lock(root_ / "locks" / (entry.lock_name + ".lock"), true, false);
    Lock lease(lease_path(root_, entry.lock_name), true, false);
    if (!lock.acquired || !lease.acquired ||
        file_stat(entry.metadata) != entry.metadata_stat) {
        return false;
    }
    std::error_code ec;
    if (!entry.path.empty()) {
        if (entry.metadata.filename() != entry.lock_name) {
            auto current = entry.metadata.parent_path() / entry.lock_name;
            if (safe_file(current)) {
                try {
                    if (Artifact::parse(read_file(current)).path ==
                        entry.path) {
                        return fs::remove(entry.metadata, ec) && !ec;
                    }
                } catch (const Error &) {
                    return false;
                }
            }
        }
        if (!fs::remove(entry.path, ec) && ec) {
            return false;
        }
    }
    return fs::remove(entry.metadata, ec) && !ec;
}

std::optional<Artifact> ArtifactStore::lookup(ArtifactKind kind,
                                              const std::string &toolchain,
                                              const std::string &identity,
                                              const ExecutionPolicy &policy,
                                              ValidationPolicy required) const {
    const auto metadata = metadata_path(kind, toolchain, identity);
    if (!safe_file(metadata)) {
        return std::nullopt;
    }
    try {
        const auto publication = file_stat(metadata);
        auto artifact = Artifact::parse(read_file(metadata));
        std::string reason;
        bool refreshed = false;
        if (artifact.kind != kind || artifact.identity != identity ||
            artifact.toolchain != toolchain || artifact.validation < required ||
            !owns(artifact) ||
            !artifact.inputs.contains_file(artifact.path.string()) ||
            !safe_file(artifact.path) ||
            !artifact.inputs.valid(reason, refreshed, policy)) {
            return std::nullopt;
        }
        if (refreshed) {
            Lock lock(lock_path(artifact), true, false);
            if (lock.acquired && file_stat(metadata) == publication) {
                atomic_write(metadata, artifact.serialize());
            }
        }
        metrics::count(metrics::Counter::ArtifactsReused);
        return artifact;
    } catch (const Error &) {
        return std::nullopt;
    }
}

void ArtifactStore::collect_temporaries() const {
    if (!exists()) {
        return;
    }
    std::optional<Lock> workspace;
    if (!global_) {
        workspace.emplace(lock_store());
    }
    if (!exists()) {
        return;
    }
    collect_abandoned(root_ / "temporary", root_ / "locks");
    std::error_code ec;
    for (fs::directory_iterator it(root_ / "metadata", ec), end;
         !ec && it != end; it.increment(ec)) {
        if (it->is_directory(ec) && !it->is_symlink(ec)) {
            collect_abandoned(it->path(), root_ / "locks");
        }
    }
}

void ArtifactStore::remove_kind(ArtifactKind kind) const {
    if (!exists()) {
        return;
    }
    std::optional<Lock> workspace;
    if (!global_) {
        workspace.emplace(lock_store());
    }
    if (!exists()) {
        return;
    }
    const auto prefix = std::string(artifact_kind_name(kind)) + "-";
    std::error_code ec;
    for (fs::directory_iterator toolchains(root_ / "metadata", ec), end;
         !ec && toolchains != end; toolchains.increment(ec)) {
        if (toolchains->is_symlink(ec) || !toolchains->is_directory(ec)) {
            continue;
        }
        std::error_code inner;
        for (fs::directory_iterator it(toolchains->path(), inner), stop;
             !inner && it != stop; it.increment(inner)) {
            auto name = it->path().filename().string();
            if (!name.starts_with(prefix) ||
                name.find(".tmp-") != std::string::npos) {
                continue;
            }
            const auto marker = name.find(superseded_marker);
            const auto entry =
                marker == std::string::npos ? name : name.substr(0, marker);
            Lock lock(root_ / "locks" / (entry + ".lock"), true, false);
            Lock lease(lease_path(root_, entry), true, false);
            if (!lock.acquired || !lease.acquired) {
                continue;
            }
            if (marker != std::string::npos) {
                if (auto stale = superseded_path(it->path(), name)) {
                    fs::remove(*stale, inner);
                }
            } else {
                try {
                    auto artifact = Artifact::parse(read_file(it->path()));
                    if (owns(artifact)) {
                        fs::remove(artifact.path, inner);
                    }
                } catch (const Error &) {
                }
            }
            fs::remove(it->path(), inner);
        }
    }
}

void ArtifactStore::remove() const {
    if (global_) {
        throw Error("the global store is cleaned with 'cache clean'");
    }
    if (!exists()) {
        return;
    }
    const auto workspace = fs::canonical(root_.parent_path());
    require_safe_ancestors(workspace);
    auto store = Lock::directory(workspace, true, false);
    if (!store.acquired) {
        throw Error("workspace store in use: " + root_.string());
    }
    if (!exists()) {
        return;
    }
    if (!marked_workspace(root_)) {
        throw Error("not a cxx_execute workspace store: " + root_.string());
    }
    fs::remove_all(root_);
}

fs::path workspace_root(const Options &options) {
    if (!options.workspace.empty()) {
        return cxx::absolute(options.workspace);
    }
    return cxx::absolute(options.script).parent_path();
}

} // namespace cxx
