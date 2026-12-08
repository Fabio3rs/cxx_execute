#pragma once
// Reverse index of the dpkg file lists (header path -> owning package),
// kept in SQLite under the cache root. libsqlite3 is loaded with dlopen
// only by the package commands: the launcher does not link it, and a
// program run never touches the index.
//
// The index holds only paths under an include directory (what header
// lookups ask for). It is brought up to date incrementally before each
// use: when the dpkg database changed, every package file list is stat'ed
// and only lists whose metadata changed are read again.
#include "cxx_execute.hpp"
#include <memory>

namespace cxx {

struct IndexedFile {
    std::string package, path;
};

class DpkgIndex {
  public:
    struct Refresh {
        bool verified = false; // every list was checked
        std::size_t lists = 0, read = 0, removed = 0, rows = 0;
    };

    // Opens (creating if needed) the index for one dpkg database directory;
    // nullptr if SQLite is unavailable or the index cannot be opened.
    static std::unique_ptr<DpkgIndex> open(const fs::path &cache_root,
                                           const fs::path &admindir, Log &log,
                                           ExecutionPolicy policy);
    ~DpkgIndex();
    DpkgIndex(const DpkgIndex &) = delete;
    DpkgIndex &operator=(const DpkgIndex &) = delete;

    // Brings the index up to date with the file lists; throws Error.
    // Unless full, nothing is examined while dpkg's info directory and
    // status file are unchanged (dpkg changes both on every operation).
    Refresh refresh(bool full = false);
    // Files whose path ends with suffix ("/curl/curl.h"); refresh first.
    std::vector<IndexedFile> owners(std::string_view suffix);

    struct Impl;

  private:
    explicit DpkgIndex(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace cxx
