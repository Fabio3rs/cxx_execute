#include "internal.hpp"
#include "sha256.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <sys/file.h>
#include <sys/stat.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <utility>

namespace cxx {
Fd::~Fd() {
    if (value >= 0) {
        ::close(value);
    }
}

Fd::Fd(Fd &&other) noexcept : value(std::exchange(other.value, -1)) {}

Fd &Fd::operator=(Fd &&other) noexcept {
    if (this != &other) {
        if (value >= 0) {
            ::close(value);
        }
        value = std::exchange(other.value, -1);
    }
    return *this;
}

std::string env(std::string_view name) {
    const char *p = std::getenv(std::string(name).c_str());
    return (p != nullptr) ? p : "";
}

// Descriptors are close-on-exec: a subprocess spawned concurrently by another
// thread must not inherit them (std::ifstream does not set O_CLOEXEC).
Fd open_read(const fs::path &path, int flags) {
    Fd fd;
    do {
        fd = Fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | flags));
    } while (fd.value < 0 && errno == EINTR);
    return fd;
}

bool read_chunks(int fd,
                 const std::function<void(const char *, std::size_t)> &sink) {
    std::array<char, 65536> buffer{};
    for (;;) {
        ssize_t n = ::read(fd, buffer.data(), buffer.size());
        if (n > 0) {
            sink(buffer.data(), static_cast<std::size_t>(n));
        } else if (n == 0) {
            return true;
        } else if (errno != EINTR) {
            return false;
        }
    }
}

std::string read_file(const fs::path &path) {
    Fd fd = open_read(path);
    if (fd.value < 0) {
        throw Error("cannot read " + path.string() + ": " +
                    std::strerror(errno));
    }

    std::string out;
    struct stat s{};
    if (::fstat(fd.value, &s) == 0 && S_ISREG(s.st_mode) && s.st_size > 0) {
        out.reserve(static_cast<std::size_t>(s.st_size));
    }
    if (!read_chunks(fd.value, [&](const char *data, std::size_t n) {
            out.append(data, n);
        })) {
        throw Error("read failed: " + path.string());
    }
    return out;
}

void write_file(const fs::path &path, std::string_view contents,
                unsigned mode) {
    Fd fd(::open(path.c_str(),
                 O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, mode));
    if (fd.value < 0) {
        throw Error("cannot create " + path.string() + ": " +
                    std::strerror(errno));
    }

    while (!contents.empty()) {
        auto n = ::write(fd.value, contents.data(), contents.size());
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            throw Error("write failed: " + path.string());
        }
        contents.remove_prefix(static_cast<std::size_t>(n));
    }
    if (::fsync(fd.value) < 0) {
        throw Error("fsync failed: " + path.string());
    }
}

void atomic_write(const fs::path &path, std::string_view contents) {
    std::string pattern = path.string() + ".tmp-XXXXXX";
    Fd fd(::mkostemp(pattern.data(), O_CLOEXEC));
    if (fd.value < 0) {
        throw Error("cannot create metadata temporary file");
    }

    try {
        while (!contents.empty()) {
            auto n = ::write(fd.value, contents.data(), contents.size());
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                throw Error("metadata write failed");
            }
            contents.remove_prefix(static_cast<std::size_t>(n));
        }
        if ((::fsync(fd.value) != 0) ||
            (::rename(pattern.c_str(), path.c_str()) != 0)) {
            throw Error("metadata publication failed");
        }

        Fd dir(::open(path.parent_path().c_str(),
                      O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (dir.value >= 0) {
            ::fsync(dir.value);
        }
    } catch (...) {
        ::unlink(pattern.c_str());
        throw;
    }
}

std::string hash(std::string_view data) {
    sha256::Hasher hasher;
    hasher.update(data);
    return sha256::hex(hasher.finish());
}

std::string file_hash(const fs::path &path) {
    Fd fd = open_read(path);
    if (fd.value < 0) {
        throw Error("cannot hash " + path.string());
    }

    sha256::Hasher hasher;
    if (!read_chunks(fd.value, [&](const char *data, std::size_t n) {
            hasher.update(data, n);
        })) {
        throw Error("cannot hash " + path.string());
    }
    return sha256::hex(hasher.finish());
}

std::string pack(const Strings &fields) {
    std::string out;
    for (const auto &f : fields) {
        auto n = static_cast<std::uint64_t>(f.size());
        for (unsigned i = 0; i < 8; ++i) {
            out.push_back(static_cast<char>((n >> (i * 8)) & 255));
        }
        out += f;
    }
    return out;
}

Strings unpack(std::string_view data) {
    if (data.size() > 64ULL * 1024 * 1024) {
        throw Error("metadata too large");
    }

    Strings out;
    while (!data.empty()) {
        if (data.size() < 8 || out.size() >= 1000000) {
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
        out.emplace_back(data.substr(0, n));
        data.remove_prefix(n);
    }
    return out;
}

namespace {
template <typename T> void put(std::string &out, T value) {
    using U = std::make_unsigned_t<T>;
    auto bits = static_cast<U>(value);
    for (unsigned i = 0; i < sizeof(T); ++i) {
        out.push_back(static_cast<char>((bits >> (8 * i)) & 0xFFU));
    }
}

template <typename T> T take(std::string_view &in) {
    using U = std::make_unsigned_t<T>;
    U bits = 0;
    for (unsigned i = 0; i < sizeof(T); ++i) {
        bits |= static_cast<U>(static_cast<unsigned char>(in[i])) << (8 * i);
    }
    in.remove_prefix(sizeof(T));
    return static_cast<T>(bits);
}

constexpr std::size_t kEncodedStatSize = 1 + 8 + 8 + 8 + 4 + 8 + 4 + 8 + 4;
} // namespace

bool FileStat::regular() const { return exists && S_ISREG(mode); }
bool FileStat::directory() const { return exists && S_ISDIR(mode); }

std::string FileStat::encode() const {
    std::string out;
    out.reserve(kEncodedStatSize);
    put<std::uint8_t>(out, exists ? 1 : 0);
    put(out, device);
    put(out, inode);
    put(out, size);
    put(out, mode);
    put(out, mtime_sec);
    put(out, mtime_nsec);
    put(out, ctime_sec);
    put(out, ctime_nsec);
    return out;
}

FileStat FileStat::decode(std::string_view data) {
    if (data.size() != kEncodedStatSize) {
        throw Error("invalid file metadata record");
    }
    FileStat s;
    const auto flag = take<std::uint8_t>(data);
    if (flag > 1) {
        throw Error("invalid file metadata record");
    }
    s.exists = flag == 1;
    s.device = take<std::uint64_t>(data);
    s.inode = take<std::uint64_t>(data);
    s.size = take<std::uint64_t>(data);
    s.mode = take<std::uint32_t>(data);
    s.mtime_sec = take<std::int64_t>(data);
    s.mtime_nsec = take<std::uint32_t>(data);
    s.ctime_sec = take<std::int64_t>(data);
    s.ctime_nsec = take<std::uint32_t>(data);
    return s;
}

FileStat to_file_stat(const struct stat &s) {
    FileStat out;
    out.exists = true;
    out.device = static_cast<std::uint64_t>(s.st_dev);
    out.inode = static_cast<std::uint64_t>(s.st_ino);
    out.size = static_cast<std::uint64_t>(s.st_size);
    out.mode = static_cast<std::uint32_t>(s.st_mode);
    out.mtime_sec = static_cast<std::int64_t>(s.st_mtim.tv_sec);
    out.mtime_nsec = static_cast<std::uint32_t>(s.st_mtim.tv_nsec);
    out.ctime_sec = static_cast<std::int64_t>(s.st_ctim.tv_sec);
    out.ctime_nsec = static_cast<std::uint32_t>(s.st_ctim.tv_nsec);
    return out;
}

FileStat file_stat(const fs::path &path) {
    struct stat s{};
    if (::stat(path.c_str(), &s) != 0) {
        return {};
    }
    return to_file_stat(s);
}

std::string hex(const Digest &digest) { return sha256::hex(digest); }

Digest digest_of(std::string_view data) {
    sha256::Hasher hasher;
    hasher.update(data);
    return hasher.finish();
}

std::string link_fingerprint(const fs::path &path) {
    std::error_code ec;
    auto resolved = fs::canonical(path, ec);
    return ec ? "missing" : resolved.string();
}

std::string effective_source(const std::string &original,
                             const std::string &name) {
    std::string source = original;
    if (source.starts_with("#!")) {
        auto end = source.find('\n');
        source =
            end == std::string::npos ? "\n" : "\n" + source.substr(end + 1);
    }
    return "#line 1 " + quote_cpp(name) + "\n" + source;
}

std::string quote_cpp(std::string_view text) {
    std::string out = "\"";
    for (unsigned char c : text) {
        if (c == '\\' || c == '"') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c < 32 || c == 127) {
            out += '\\';
            out += static_cast<char>('0' + ((c >> 6) & 7));
            out += static_cast<char>('0' + ((c >> 3) & 7));
            out += static_cast<char>('0' + (c & 7));
        } else {
            out += static_cast<char>(c);
        }
    }
    return out + '"';
}

std::string trim(std::string_view text) {
    auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    return std::string(
        text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1));
}

Strings split_args(std::string_view text) {
    Strings out;
    std::string word;
    char quote = 0;
    bool started = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (c == '\0') {
            throw Error("NUL in argument string");
        }
        if (c == '\\' && quote != '\'') {
            if (++i == text.size()) {
                throw Error("trailing escape in argument string");
            }
            word += text[i];
            started = true;
        } else if (quote != 0) {
            if (c == quote) {
                quote = 0;
            } else {
                word += c;
            }
            started = true;
        } else if (c == '\'' || c == '"') {
            quote = c;
            started = true;
        } else if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (started) {
                out.push_back(word);
                word.clear();
                started = false;
            }
        } else {
            word += c;
            started = true;
        }
    }

    if (quote != 0) {
        throw Error("unterminated quote in argument string");
    }
    if (started) {
        out.push_back(word);
    }
    return out;
}

void append(Strings &target, const Strings &source) {
    target.insert(target.end(), source.begin(), source.end());
}

fs::path absolute(const fs::path &path) {
    auto result = fs::absolute(path);
    // '..' must follow directory symlinks before being simplified. Preserve
    // the final filename: the clang++ invocation name has driver semantics.
    for (const auto &component : result) {
        if (component == "..") {
            return (fs::weakly_canonical(result.parent_path()) /
                    result.filename())
                .lexically_normal();
        }
    }
    return result.lexically_normal();
}

bool within(const fs::path &child, const fs::path &parent) {
    auto c = cxx::absolute(child);
    auto p = cxx::absolute(parent);
    auto a = c.begin();
    for (auto b = p.begin(); b != p.end(); ++a, ++b) {
        if (a == c.end() || *a != *b) {
            return false;
        }
    }
    return true;
}

fs::path xdg(std::string_view variable, std::string_view fallback) {
    auto value = env(variable);
    if (!value.empty() && fs::path(value).is_absolute()) {
        return value;
    }

    auto home = env("HOME");
    if (home.empty() || !fs::path(home).is_absolute()) {
        throw Error("HOME or an absolute " + std::string(variable) +
                    " is required");
    }
    return fs::path(home) / fallback;
}

void require_safe_ancestors(const fs::path &directory) {
    std::vector<fs::path> ancestors;
    for (auto path = directory; !path.empty();) {
        ancestors.push_back(path);
        auto next = path.parent_path();
        if (next == path) {
            break;
        }
        path = next;
    }
    std::ranges::reverse(ancestors);

    struct stat root_status{};
    if (::stat("/", &root_status) != 0) {
        throw Error("cannot inspect filesystem root");
    }
    for (const auto &ancestor : ancestors) {
        struct stat status{};
        if (::stat(ancestor.c_str(), &status) != 0 ||
            (status.st_uid != root_status.st_uid &&
             status.st_uid != ::geteuid()) ||
            ((status.st_mode & 0022) != 0 && (status.st_mode & S_ISVTX) == 0)) {
            throw Error("unsafe cache ancestor: " + ancestor.string());
        }
        // A private ancestor prevents other users reaching any descendants.
        if (status.st_uid == ::geteuid() && (status.st_mode & 0077) == 0) {
            break;
        }
    }
}

void private_dir(const fs::path &path) {
    if ((::mkdir(path.c_str(), 0700) != 0) && errno != EEXIST) {
        throw Error("cannot create directory " + path.string());
    }

    struct stat s{};
    if ((::lstat(path.c_str(), &s) != 0) || !S_ISDIR(s.st_mode) ||
        s.st_uid != ::geteuid() || ((s.st_mode & 0077) != 0U)) {
        throw Error("unsafe cache directory (must be owned by this user, mode "
                    "0700, not a symlink): " +
                    path.string());
    }
}

bool trusted_toolchain_file(const fs::path &path) {
    auto trusted = [](const fs::path &p, bool regular) {
        struct stat s{};
        return ::stat(p.c_str(), &s) == 0 &&
               (regular ? S_ISREG(s.st_mode) : S_ISDIR(s.st_mode)) &&
               (s.st_uid == 0 || s.st_uid == ::geteuid()) &&
               (s.st_mode & 0022) == 0;
    };
    return trusted(path, true) && trusted(path.parent_path(), false);
}

bool safe_file(const fs::path &path) {
    struct stat s{};
    return (::lstat(path.c_str(), &s) == 0) && S_ISREG(s.st_mode) &&
           s.st_uid == ::geteuid() && ((s.st_mode & 0022) == 0U);
}

TempDir::TempDir(const fs::path &parent) {
    std::string name = (parent / "job-XXXXXX").string();
    if (::mkdtemp(name.data()) == nullptr) {
        throw Error("cannot create temporary directory: " +
                    std::string(std::strerror(errno)));
    }

    path = name;
    lease = Fd(::open((path / ".lease").c_str(),
                      O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (lease.value < 0 || ::flock(lease.value, LOCK_EX) != 0) {
        throw Error("cannot acquire temporary directory lease");
    }
}

TempDir::~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
}

Lock::Lock(const fs::path &path, bool exclusive, bool wait) {
    fd = Fd(
        ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (fd.value < 0 || !safe_file(path)) {
        throw Error("unsafe or inaccessible lock: " + path.string());
    }
    acquire(exclusive, wait);
}

Lock::Lock(Fd descriptor, bool exclusive, bool wait)
    : fd(std::move(descriptor)) {
    acquire(exclusive, wait);
}

Lock Lock::directory(const fs::path &path, bool exclusive, bool wait) {
    Fd fd(
        ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (fd.value < 0) {
        throw Error("cannot open lock directory: " + path.string());
    }
    return Lock(std::move(fd), exclusive, wait);
}

void Lock::acquire(bool exclusive, bool wait) {
    for (;;) {
        check_interrupted();
        if (::flock(fd.value, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0) {
            acquired = true;
            return;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno != EWOULDBLOCK && errno != EAGAIN) {
            throw Error("cannot acquire lock");
        }
        if (!wait) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void Log::message(std::string_view text) const {
    if (verbose) {
        std::cerr << text << '\n';
    }
}

void Log::timing(std::string label, Clock::time_point begin) {
    stages.emplace_back(
        std::move(label),
        std::chrono::duration<double, std::milli>(Clock::now() - begin)
            .count());
}

void Log::report() const {
    const auto elapsed =
        std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    if (timings) {
        for (const auto &[name, ms] : stages) {
            std::cerr << name << ": " << std::fixed << std::setprecision(3)
                      << ms << " ms\n";
        }
        std::cerr << "Launcher until exec: " << elapsed << " ms\n";
    }
    metrics::report(std::cerr, elapsed);
}

} // namespace cxx
