#pragma once
// Helpers shared by the launcher's translation units; not part of the
// library interface.
#include "cxx_execute.hpp"
#include <stop_token>
#include <sys/stat.h>

namespace cxx {
struct TaskCanceled {};
Result process(const ProcessSpec &spec, std::stop_token stop);

FileStat to_file_stat(const struct stat &status);

// Opens for reading with O_CLOEXEC; value < 0 on failure (errno set).
// Throws unless directory and each ancestor (up to the first one private to
// this user) is owned by this user or root and not writable by others
// without the sticky bit: nobody else can replace entries beneath it.
void require_safe_ancestors(const fs::path &directory);

// An executable by path, or searched in PATH; throws Error (127).
std::string find_executable(const std::string &name);

// flags: added to O_RDONLY | O_CLOEXEC | O_NOCTTY.
Fd open_read(const fs::path &path, int flags = 0);

// Calls sink(data, size) for each chunk read from fd; false on a read error.
bool read_chunks(int fd,
                 const std::function<void(const char *, std::size_t)> &sink);
// Observes one regular file at an absolute path: metadata, canonical path
// and digest from a single read that also detects concurrent modification.
// The content is returned through contents when requested.
FileRecord inspect_file(const std::string &path, std::string *contents);
} // namespace cxx
