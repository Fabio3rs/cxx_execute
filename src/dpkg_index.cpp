#include "dpkg_index.hpp"
#include "internal.hpp"
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace cxx {
namespace {
// The part of the SQLite C API used here, declared locally: the launcher
// does not build against SQLite headers or link the library.
struct sqlite3;
struct sqlite3_stmt;
using sqlite3_int64 = long long;
constexpr int kOk = 0;
constexpr int kRow = 100;
constexpr int kDone = 101;
constexpr int kOpenReadWrite = 0x00000002;
constexpr int kOpenCreate = 0x00000004;
constexpr int kOpenNoMutex = 0x00008000;
constexpr int kOpenNoFollow = 0x01000000;
const auto kTransient = reinterpret_cast<void (*)(void *)>(-1);

constexpr std::string_view kSchemaVersion = "dpkg-index-2";

struct Api {
    void *handle = nullptr;
    int (*open_v2)(const char *, sqlite3 **, int, const char *) = nullptr;
    int (*close_v2)(sqlite3 *) = nullptr;
    int (*exec)(sqlite3 *, const char *, int (*)(void *, int, char **, char **),
                void *, char **) = nullptr;
    int (*prepare_v2)(sqlite3 *, const char *, int, sqlite3_stmt **,
                      const char **) = nullptr;
    int (*bind_text)(sqlite3_stmt *, int, const char *, int,
                     void (*)(void *)) = nullptr;
    int (*bind_int64)(sqlite3_stmt *, int, sqlite3_int64) = nullptr;
    int (*step)(sqlite3_stmt *) = nullptr;
    sqlite3_int64 (*column_int64)(sqlite3_stmt *, int) = nullptr;
    sqlite3_int64 (*last_insert_rowid)(sqlite3 *) = nullptr;
    const unsigned char *(*column_text)(sqlite3_stmt *, int) = nullptr;
    int (*column_bytes)(sqlite3_stmt *, int) = nullptr;
    int (*reset)(sqlite3_stmt *) = nullptr;
    int (*finalize)(sqlite3_stmt *) = nullptr;
    const char *(*errmsg)(sqlite3 *) = nullptr;
    int (*busy_timeout)(sqlite3 *, int) = nullptr;
    void (*free)(void *) = nullptr;

    // Loaded once per process; nullptr when libsqlite3 is not installed.
    static const Api *load() {
        static const Api *api = []() -> const Api * {
            static Api a;
            a.handle = dlopen("libsqlite3.so.0", RTLD_NOW | RTLD_LOCAL);
            if (a.handle == nullptr) {
                return nullptr;
            }
            bool ok = true;
            auto bind = [&](auto &function, const char *name) {
                void *symbol = dlsym(a.handle, name);
                ok = ok && symbol != nullptr;
                function = reinterpret_cast<
                    std::remove_reference_t<decltype(function)>>(symbol);
            };
            bind(a.open_v2, "sqlite3_open_v2");
            bind(a.close_v2, "sqlite3_close_v2");
            bind(a.exec, "sqlite3_exec");
            bind(a.prepare_v2, "sqlite3_prepare_v2");
            bind(a.bind_text, "sqlite3_bind_text");
            bind(a.bind_int64, "sqlite3_bind_int64");
            bind(a.step, "sqlite3_step");
            bind(a.column_int64, "sqlite3_column_int64");
            bind(a.last_insert_rowid, "sqlite3_last_insert_rowid");
            bind(a.column_text, "sqlite3_column_text");
            bind(a.column_bytes, "sqlite3_column_bytes");
            bind(a.reset, "sqlite3_reset");
            bind(a.finalize, "sqlite3_finalize");
            bind(a.errmsg, "sqlite3_errmsg");
            bind(a.busy_timeout, "sqlite3_busy_timeout");
            bind(a.free, "sqlite3_free");
            return ok ? &a : nullptr;
        }();
        return api;
    }
};

class Statement {
  public:
    Statement(const Api &api, sqlite3 *db, std::string_view sql) : api_(api) {
        if (api.prepare_v2(db, sql.data(), static_cast<int>(sql.size()), &stmt_,
                           nullptr) != kOk) {
            throw Error("SQLite: " + std::string(api.errmsg(db)));
        }
    }
    ~Statement() { api_.finalize(stmt_); }
    Statement(const Statement &) = delete;
    Statement &operator=(const Statement &) = delete;

    Statement &bind(int index, std::string_view text) {
        api_.bind_text(stmt_, index, text.data(), static_cast<int>(text.size()),
                       kTransient);
        return *this;
    }
    Statement &bind(int index, sqlite3_int64 value) {
        api_.bind_int64(stmt_, index, value);
        return *this;
    }
    sqlite3_int64 integer(int column) const {
        return api_.column_int64(stmt_, column);
    }
    bool step(sqlite3 *db) {
        int rc = api_.step(stmt_);
        if (rc == kRow) {
            return true;
        }
        if (rc != kDone) {
            throw Error("SQLite: " + std::string(api_.errmsg(db)));
        }
        return false;
    }
    std::string text(int column) const {
        const auto *data = api_.column_text(stmt_, column);
        return data == nullptr
                   ? std::string()
                   : std::string(reinterpret_cast<const char *>(data),
                                 static_cast<std::size_t>(
                                     api_.column_bytes(stmt_, column)));
    }
    void reset() { api_.reset(stmt_); }

  private:
    const Api &api_;
    sqlite3_stmt *stmt_ = nullptr;
};

// Metadata that changes whenever a file is rewritten or replaced.
std::string stamp(const struct stat &s) {
    return std::to_string(s.st_ino) + ":" + std::to_string(s.st_size) + ":" +
           std::to_string(s.st_mtim.tv_sec) + "." +
           std::to_string(s.st_mtim.tv_nsec) + ":" +
           std::to_string(s.st_ctim.tv_sec) + "." +
           std::to_string(s.st_ctim.tv_nsec);
}
} // namespace

struct DpkgIndex::Impl {
    const Api &api;
    sqlite3 *db = nullptr;
    fs::path admindir, info, database_path;
    Log &log;
    ExecutionPolicy policy;

    Impl(const Api &a, Log &l, ExecutionPolicy p) : api(a), log(l), policy(p) {}
    ~Impl() {
        if (db != nullptr) {
            api.close_v2(db);
        }
    }
    Impl(const Impl &) = delete;
    Impl &operator=(const Impl &) = delete;

    void exec(const char *sql) const {
        char *message = nullptr;
        if (api.exec(db, sql, nullptr, nullptr, &message) != kOk) {
            std::string text = message != nullptr ? message : "error";
            api.free(message);
            throw Error("SQLite: " + text);
        }
    }

    // The info directory and the status file, as dpkg changes them.
    std::string database_state() const {
        std::string out;
        for (const auto &path : {info, admindir / "status"}) {
            struct stat s{};
            if (::lstat(path.c_str(), &s) != 0) {
                return {}; // never equal to a recorded state
            }
            out += stamp(s) + ";";
        }
        return out;
    }

    // package -> stamp of its .list, read through one directory handle.
    std::unordered_map<std::string, std::string> current_lists() const {
        std::unordered_map<std::string, std::string> out;
        Fd dir(::open(info.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (dir.value < 0) {
            throw Error("cannot open " + info.string());
        }
        // fdopendir takes ownership of its descriptor: give it a copy.
        DIR *stream = fdopendir(::dup(dir.value));
        if (stream == nullptr) {
            throw Error("cannot read " + info.string());
        }
        while (auto *entry = readdir(stream)) {
            std::string_view name = entry->d_name;
            if (!name.ends_with(".list") || name.size() <= 5) {
                continue;
            }
            struct stat s{};
            if (fstatat(dir.value, entry->d_name, &s, AT_SYMLINK_NOFOLLOW) !=
                    0 ||
                !S_ISREG(s.st_mode)) {
                continue;
            }
            out.emplace(name.substr(0, name.size() - 5), stamp(s));
        }
        closedir(stream);
        return out;
    }
};

DpkgIndex::DpkgIndex(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
DpkgIndex::~DpkgIndex() = default;

std::unique_ptr<DpkgIndex> DpkgIndex::open(const fs::path &cache_root,
                                           const fs::path &admindir, Log &log,
                                           ExecutionPolicy policy) {
    const auto *api = Api::load();
    if (api == nullptr) {
        log.message("libsqlite3 unavailable: package lookups read the dpkg "
                    "file lists directly");
        return nullptr;
    }
    try {
        auto impl = std::make_unique<Impl>(*api, log, policy);
        impl->admindir = admindir;
        impl->info = admindir / "info";
        const auto directory = cache_root / "packages";
        private_dir(directory);
        // One index per database directory (DPKG_ADMINDIR may differ).
        impl->database_path =
            directory /
            ("dpkg-" + hash(cxx::absolute(admindir).string()).substr(0, 16) +
             ".sqlite3");
        if (api->open_v2(impl->database_path.c_str(), &impl->db,
                         kOpenReadWrite | kOpenCreate | kOpenNoMutex |
                             kOpenNoFollow,
                         nullptr) != kOk) {
            throw Error("cannot open " + impl->database_path.string());
        }
        api->busy_timeout(impl->db, 30000);
        impl->exec("PRAGMA journal_mode=WAL;PRAGMA synchronous=NORMAL;"
                   "CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY, "
                   "value TEXT NOT NULL) WITHOUT ROWID;");
        // A different layout is discarded, never reinterpreted.
        std::string stored;
        {
            Statement version(*api, impl->db,
                              "SELECT value FROM meta WHERE key='schema'");
            stored = version.step(impl->db) ? version.text(0) : "";
        }
        if (stored != kSchemaVersion) {
            impl->exec("BEGIN IMMEDIATE;"
                       "DROP TABLE IF EXISTS files;DROP TABLE IF EXISTS lists;"
                       "DROP TABLE IF EXISTS dirs;"
                       "DROP TABLE IF EXISTS packages;DELETE FROM meta;"
                       // Directories and package names are shared by many
                       // paths: stored once, referenced by id.
                       "CREATE TABLE packages(id INTEGER PRIMARY KEY, "
                       "name TEXT NOT NULL UNIQUE, stamp TEXT NOT NULL);"
                       "CREATE TABLE dirs(id INTEGER PRIMARY KEY, "
                       "path TEXT NOT NULL UNIQUE);"
                       "CREATE TABLE files(name TEXT NOT NULL, "
                       "dir INTEGER NOT NULL, package INTEGER NOT NULL);"
                       "CREATE INDEX files_name ON files(name);"
                       "CREATE INDEX files_package ON files(package);");
            Statement set(*api, impl->db,
                          "INSERT INTO meta(key,value) VALUES('schema',?)");
            set.bind(1, kSchemaVersion).step(impl->db);
            impl->exec("COMMIT;");
        }
        return std::unique_ptr<DpkgIndex>(new DpkgIndex(std::move(impl)));
    } catch (const Error &e) {
        log.message("dpkg index unavailable: " + std::string(e.what()));
        return nullptr;
    }
}

DpkgIndex::Refresh DpkgIndex::refresh(bool full) {
    auto &d = *impl_;
    Refresh out;
    auto begin = Clock::now();

    // dpkg replaces a package's list by rename (the directory changes) and
    // rewrites its status file on every operation: when neither changed,
    // the lists did not either. Captured before the lists are examined, so
    // a change during the refresh is seen next time.
    const auto state = d.database_state();
    {
        Statement get(d.api, d.db, "SELECT value FROM meta WHERE key='state'");
        if (!full && get.step(d.db) && get.text(0) == state) {
            d.log.timing("dpkg index check", begin);
            return out;
        }
    }
    out.verified = true;
    const auto lists = d.current_lists();
    out.lists = lists.size();

    struct Stored {
        sqlite3_int64 id;
        std::string stamp;
    };
    std::unordered_map<std::string, Stored> stored;
    {
        Statement all(d.api, d.db, "SELECT name, id, stamp FROM packages");
        while (all.step(d.db)) {
            stored.emplace(all.text(0), Stored{all.integer(1), all.text(2)});
        }
    }
    std::vector<std::string> changed;
    std::vector<std::string> removed;
    for (const auto &[package, s] : lists) {
        auto it = stored.find(package);
        if (it == stored.end() || it->second.stamp != s) {
            changed.push_back(package);
        }
    }
    for (const auto &[package, s] : stored) {
        if (!lists.contains(package)) {
            removed.push_back(package);
        }
    }
    d.log.timing("dpkg index check", begin);

    // Lists are read after they were stat'ed: a list rewritten in between
    // is recorded with its older stamp and read again next time.
    begin = Clock::now();
    std::vector<std::vector<std::string>> paths(changed.size());
    parallel_for(d.policy, changed.size(), [&](std::size_t i) {
        std::string text;
        try {
            text = read_file(d.info / (changed[i] + ".list"));
        } catch (const Error &) {
            return; // removed meanwhile: indexed as empty until next check
        }
        std::size_t start = 0;
        while (start < text.size()) {
            auto end = text.find('\n', start);
            end = end == std::string::npos ? text.size() : end;
            std::string_view line(text.data() + start, end - start);
            if (line.find("/include/") != std::string_view::npos &&
                !line.ends_with("/")) {
                paths[i].emplace_back(line);
            }
            start = end + 1;
        }
    });

    d.exec("BEGIN IMMEDIATE;");
    {
        // Another process brought the index to this state while the lists
        // were read: nothing to write.
        Statement get(d.api, d.db, "SELECT value FROM meta WHERE key='state'");
        if (!full && get.step(d.db) && get.text(0) == state) {
            get.reset();
            d.exec("ROLLBACK;");
            out.read = 0;
            return out;
        }
    }
    try {
        Statement drop_files(d.api, d.db, "DELETE FROM files WHERE package=?");
        Statement drop_package(d.api, d.db, "DELETE FROM packages WHERE id=?");
        Statement find_package(d.api, d.db,
                               "SELECT id FROM packages WHERE name=?");
        Statement add_package(d.api, d.db,
                              "INSERT INTO packages(name,stamp) VALUES(?,?)");
        Statement add_dir(d.api, d.db,
                          "INSERT OR IGNORE INTO dirs(path) VALUES(?)");
        Statement find_dir(d.api, d.db, "SELECT id FROM dirs WHERE path=?");
        Statement add_file(d.api, d.db,
                           "INSERT INTO files(name,dir,package) VALUES(?,?,?)");
        // Looked up inside the transaction: another process may have
        // refreshed since the stamps were read.
        auto forget = [&](const std::string &package) {
            find_package.bind(1, package);
            if (find_package.step(d.db)) {
                auto id = find_package.integer(0);
                drop_files.bind(1, id).step(d.db);
                drop_files.reset();
                drop_package.bind(1, id).step(d.db);
                drop_package.reset();
            }
            find_package.reset();
        };
        std::unordered_map<std::string, sqlite3_int64> dirs;
        auto dir_id = [&](std::string_view path) {
            auto [it, inserted] = dirs.try_emplace(std::string(path), 0);
            if (inserted) {
                add_dir.bind(1, path).step(d.db);
                add_dir.reset();
                find_dir.bind(1, path);
                find_dir.step(d.db);
                it->second = find_dir.integer(0);
                find_dir.reset();
            }
            return it->second;
        };
        for (const auto &package : removed) {
            forget(package);
            ++out.removed;
        }
        for (std::size_t i = 0; i < changed.size(); ++i) {
            const auto &package = changed[i];
            forget(package);
            add_package.bind(1, package).bind(2, lists.at(package)).step(d.db);
            add_package.reset();
            const auto id = d.api.last_insert_rowid(d.db);
            for (const auto &path : paths[i]) {
                auto slash = path.rfind('/');
                std::string_view view(path);
                add_file.bind(1, view.substr(slash + 1))
                    .bind(2, dir_id(view.substr(0, slash)))
                    .bind(3, id)
                    .step(d.db);
                add_file.reset();
                ++out.rows;
            }
            ++out.read;
        }
        if (out.removed != 0) {
            d.exec("DELETE FROM dirs WHERE id NOT IN "
                   "(SELECT DISTINCT dir FROM files);");
        }
        Statement set(d.api, d.db,
                      "INSERT OR REPLACE INTO meta(key,value) "
                      "VALUES('state',?)");
        set.bind(1, state).step(d.db);
    } catch (...) {
        d.exec("ROLLBACK;");
        throw;
    }
    d.exec("COMMIT;");
    d.log.timing("dpkg index update", begin);

    // Space freed by removals (or an older layout) is returned once it is
    // a large part of the file.
    auto pragma = [&](const char *sql) {
        Statement st(d.api, d.db, sql);
        return st.step(d.db) ? st.integer(0) : 0;
    };
    if (pragma("PRAGMA freelist_count") * 4 > pragma("PRAGMA page_count")) {
        begin = Clock::now();
        d.exec("VACUUM;");
        d.log.timing("dpkg index compaction", begin);
    }
    return out;
}

std::vector<IndexedFile> DpkgIndex::owners(std::string_view suffix) {
    auto &d = *impl_;
    std::vector<IndexedFile> out;
    auto name = suffix.substr(suffix.rfind('/') + 1);
    Statement query(d.api, d.db,
                    "SELECT p.name, d.path FROM files f "
                    "JOIN dirs d ON d.id = f.dir "
                    "JOIN packages p ON p.id = f.package "
                    "WHERE f.name=? ORDER BY p.name, d.path");
    query.bind(1, name);
    while (query.step(d.db)) {
        auto path = query.text(1) + "/" + std::string(name);
        if (path.ends_with(suffix)) {
            out.push_back({query.text(0), std::move(path)});
        }
    }
    return out;
}

} // namespace cxx
