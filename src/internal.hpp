#pragma once
// Helpers shared by the launcher's translation units; not part of the
// library interface.
#include "cxx_execute.hpp"
#include <sys/stat.h>

namespace cxx {
FileStat to_file_stat(const struct stat &status);

// Opens for reading with O_CLOEXEC; value < 0 on failure (errno set).
Fd open_read(const fs::path &path);

// Calls sink(data, size) for each chunk read from fd; false on a read error.
bool read_chunks(int fd,
                 const std::function<void(const char *, std::size_t)> &sink);
} // namespace cxx
