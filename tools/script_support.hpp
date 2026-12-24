#pragma once
// Standalone support for the project's executable C++ scripts. No build-library
// linkage.
#include "../third_party/picosha2/picosha2.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iomanip>
#include <iostream>
#include <map>
#include <numeric>
#include <optional>
#include <poll.h>
#include <regex>
#include <signal.h>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <variant>
#include <vector>

extern char **environ;

namespace script {
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Args = std::vector<std::string>;
using Env = std::map<std::string, std::string>;

inline void require(bool ok, const std::string &message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

inline std::string read(const fs::path &p) {
    std::ifstream f(p, std::ios::binary);
    require(bool(f), "Cannot read " + p.string());
    return {std::istreambuf_iterator<char>(f), {}};
}

inline void write(const fs::path &p, const std::string &s) {
    if (!p.parent_path().empty()) {
        fs::create_directories(p.parent_path());
    }
    std::ofstream f(p, std::ios::binary);
    f << s;
    require(bool(f), "Cannot write " + p.string());
}

inline Args split(const std::string &s, char delimiter = ',') {
    Args result;
    std::istringstream in(s);
    std::string v;
    while (std::getline(in, v, delimiter)) {
        result.push_back(v);
    }
    return result;
}

inline Env environment() {
    Env e;
    for (auto *p = environ; *p != nullptr; ++p) {
        std::string s = *p;
        auto at = s.find('=');
        e[s.substr(0, at)] = s.substr(at + 1);
    }
    return e;
}

inline Env isolated(const fs::path &root) {
    auto e = environment();
    for (const auto *key :
         {"CXX", "CXXFLAGS", "CPPFLAGS", "LDFLAGS", "LDLIBS", "CPATH",
          "CPLUS_INCLUDE_PATH", "LIBRARY_PATH", "COMPILER_PATH",
          "DEPENDENCIES_OUTPUT", "SUNPRO_DEPENDENCIES", "CXX_MODULE_PATH"}) {
        e.erase(key);
    }
    e["XDG_CACHE_HOME"] = (root / "cache").string();
    e["XDG_CONFIG_HOME"] = (root / "config").string();
    // Module search: no registry or module directory of the user's.
    e["XDG_DATA_HOME"] = (root / "data").string();
    return e;
}

inline std::string which(const std::string &name) {
    if (name.find('/') != std::string::npos) {
        return access(name.c_str(), X_OK) == 0 ? fs::absolute(name).string()
                                               : "";
    }
    auto e = environment();
    for (auto &dir : split(e["PATH"], ':')) {
        auto p = fs::path(dir.empty() ? "." : dir) / name;
        if (access(p.c_str(), X_OK) == 0) {
            return fs::absolute(p).string();
        }
    }
    return "";
}

struct Temp {
    fs::path path;
    bool retain = false;

    Temp() {
        std::string s =
            (fs::temp_directory_path() / "cxx-script-XXXXXX").string();
        require(mkdtemp(s.data()) != nullptr, "mkdtemp failed");
        path = s;
    }

    ~Temp() {
        if (!retain) {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    }

    Temp(const Temp &) = delete;
    Temp &operator=(const Temp &) = delete;
};

inline double milliseconds(Clock::duration d) {
    return std::chrono::duration<double, std::milli>(d).count();
}

struct Result {
    int code;
    std::string out, err;
    double main_ms = 0;
};

struct Process {
    Temp io;
    pid_t pid = -1;
    int status = 0;
    bool done = false;
    int marker = -1;
    int pidfd = -1;
    double main_ms = 0;
    Clock::time_point start;

    Process(const Args &args, Env env = environment(), const fs::path &cwd = {},
            const std::string &input = "", bool measure = false,
            bool separate_session = false) {
        require(!args.empty(), "Empty command");
        write(io.path / "in", input);
        write(io.path / "out", "");
        write(io.path / "err", "");
        if (measure) {
            env["CXX_EXECUTE_BENCH_FD"] = "3";
        }

        Args vars;
        for (auto &[k, v] : env) {
            vars.push_back(k + "=" + v);
        }

        int pipefd[2] = {-1, -1};
        if (measure) {
            require(pipe2(pipefd, O_CLOEXEC) == 0, "pipe failed");
            marker = pipefd[0];
        }

        std::vector<char *> av;
        std::vector<char *> ev;
        for (const auto &a : args) {
            av.push_back(const_cast<char *>(a.c_str()));
        }
        av.push_back(nullptr);
        for (auto &v : vars) {
            ev.push_back(v.data());
        }
        ev.push_back(nullptr);

        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_addopen(&actions, 0, (io.path / "in").c_str(),
                                         O_RDONLY, 0600);
        posix_spawn_file_actions_addopen(&actions, 1, (io.path / "out").c_str(),
                                         O_WRONLY, 0600);
        posix_spawn_file_actions_addopen(&actions, 2, (io.path / "err").c_str(),
                                         O_WRONLY, 0600);
        if (!cwd.empty()) {
            posix_spawn_file_actions_addchdir_np(&actions, cwd.c_str());
        }
        if (measure) {
            posix_spawn_file_actions_adddup2(&actions, pipefd[1], 3);
            if (pipefd[1] != 3) {
                posix_spawn_file_actions_addclose(&actions, pipefd[1]);
            }
        }

        posix_spawnattr_t attr;
        posix_spawnattr_init(&attr);
        posix_spawnattr_setflags(
            &attr, separate_session ? POSIX_SPAWN_SETSID : POSIX_SPAWN_SETPGROUP);
        posix_spawnattr_setpgroup(&attr, 0);

        start = Clock::now();
        int error =
            posix_spawnp(&pid, av[0], &actions, &attr, av.data(), ev.data());
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attr);
        if (measure) {
            close(pipefd[1]);
        }
        if (error != 0) {
            if (marker >= 0) {
                close(marker);
            }
            marker = -1;
            pid = -1;
            throw std::runtime_error("spawn " + args[0] + ": " +
                                     strerror(error));
        }

        pidfd = syscall(SYS_pidfd_open, pid, 0);
    }

    bool poll() {
        if (!done) {
            auto r = waitpid(pid, &status, WNOHANG);
            if (r == pid) {
                done = true;
            } else if (r < 0 && errno != EINTR) {
                throw std::runtime_error("waitpid failed");
            }
        }
        return done;
    }

    Result wait(int seconds = 90) {
        auto deadline = start + std::chrono::seconds(seconds);
        if (marker >= 0) {
            pollfd fd{.fd = marker, .events = POLLIN, .revents = 0};
            int r = 0;
            do {
                r = ::poll(&fd, 1,
                           std::max(0, int(std::chrono::duration_cast<
                                               std::chrono::milliseconds>(
                                               deadline - Clock::now())
                                               .count())));
            } while (r < 0 && errno == EINTR);
            char c = 0;
            bool ok = r > 0 && ::read(marker, &c, 1) == 1 && c == '!';
            main_ms = milliseconds(Clock::now() - start);
            close(marker);
            marker = -1;
            require(ok, "Missing first-main marker: " + read(io.path / "err"));
        }

        while (!poll()) {
            require(Clock::now() < deadline,
                    "Process timeout: " + read(io.path / "err"));
            if (pidfd >= 0) {
                pollfd fd{.fd = pidfd, .events = POLLIN, .revents = 0};
                const auto remaining =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - Clock::now())
                        .count();
                const int result = ::poll(&fd, 1, std::max(0, int(remaining)));
                require(result >= 0 || errno == EINTR, "pidfd poll failed");
            } else {
                // Older kernels may not implement pidfd_open.
                std::this_thread::sleep_for(1ms);
            }
        }

        return {.code =
                    WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status),
                .out = read(io.path / "out"),
                .err = read(io.path / "err"),
                .main_ms = main_ms};
    }

    ~Process() {
        if (pid > 0 && !done) {
            kill(-pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
        }
        if (marker >= 0) {
            close(marker);
        }
        if (pidfd >= 0) {
            close(pidfd);
        }
    }
};

inline Result run(const Args &args, const Env &env = environment(),
                  const fs::path &cwd = {}, const std::string &input = "",
                  bool measure = false) {
    Process p(args, env, cwd, input, measure);
    return p.wait(180);
}

inline Result checked(const Args &args, const Env &env = environment(),
                      const fs::path &cwd = {}) {
    auto r = run(args, env, cwd);
    require(r.code == 0, "Command failed: " + args[0] + "\n" + r.err);
    return r;
}

inline void contains(const std::string &s, const std::string &part) {
    require(s.find(part) != std::string::npos,
            "Missing '" + part + "' in:\n" + s);
}

inline void excludes(const std::string &s, const std::string &part) {
    require(s.find(part) == std::string::npos,
            "Unexpected '" + part + "' in:\n" + s);
}

inline std::vector<fs::path> files(const fs::path &root,
                                   const std::string &suffix = "") {
    std::vector<fs::path> v;
    if (fs::exists(root)) {
        for (const auto &e : fs::recursive_directory_iterator(root)) {
            if (e.is_regular_file() &&
                (suffix.empty() || e.path().extension() == suffix)) {
                v.push_back(e.path());
            }
        }
    }

    std::ranges::sort(v);
    return v;
}

inline uintmax_t size(const fs::path &root) {
    uintmax_t n = 0;
    for (auto &p : files(root)) {
        if (!fs::is_symlink(p)) {
            n += fs::file_size(p);
        }
    }
    return n;
}

inline std::string sha256(const fs::path &p) {
    auto s = read(p);
    return picosha2::hash256_hex_string(s);
}

inline Args unpack(const std::string &data) {
    Args fields;
    size_t pos = 0;
    while (pos < data.size()) {
        require(data.size() - pos >= 8, "Truncated manifest");
        uint64_t n = 0;
        for (int i = 0; i < 8; ++i) {
            n |= uint64_t(static_cast<unsigned char>(data[pos++])) << (8 * i);
        }
        require(n <= data.size() - pos, "Truncated manifest field");
        fields.push_back(data.substr(pos, n));
        pos += n;
    }
    return fields;
}

inline std::string pack(const Args &fields) {
    std::string s;
    for (const auto &f : fields) {
        uint64_t n = f.size();
        for (int i = 0; i < 8; ++i) {
            s += char(n >> (i * 8));
        }
        s += f;
    }
    return s;
}

struct Json {
    using Array = std::vector<Json>;
    using Object = std::map<std::string, Json>;
    std::variant<std::nullptr_t, bool, double, std::string, Array, Object>
        value = nullptr;

    Json() = default;
    Json(bool v) : value(v) {}
    Json(double v) : value(v) {}
    Json(int v) : value(double(v)) {}
    Json(uintmax_t v) : value(double(v)) {}
    Json(const char *v) : value(std::string(v)) {}
    Json(std::string v) : value(std::move(v)) {}
    Json(Array v) : value(std::move(v)) {}
    Json(Object v) : value(std::move(v)) {}

    Json(const Args &a) : value(Array{}) {
        for (const auto &s : a) {
            push(s);
        }
    }

    Json &operator[](const std::string &key) {
        if (!std::holds_alternative<Object>(value)) {
            value = Object{};
        }
        return std::get<Object>(value)[key];
    }

    void push(Json v) {
        if (!std::holds_alternative<Array>(value)) {
            value = Array{};
        }
        std::get<Array>(value).push_back(std::move(v));
    }

    static std::string quote(const std::string &s) {
        std::ostringstream o;
        o << '"';
        for (unsigned char c : s) {
            if (c == '"' || c == '\\') {
                o << '\\' << c;
            } else if (c < 32) {
                o << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                  << int(c) << std::dec;
            } else {
                o << c;
            }
        }
        o << '"';
        return o.str();
    }

    [[nodiscard]] std::string dump() const {
        return std::visit(
            [](auto &&v) -> std::string {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, std::nullptr_t>) {
                    return "null";
                } else if constexpr (std::is_same_v<T, bool>) {
                    return v ? "true" : "false";
                } else if constexpr (std::is_same_v<T, double>) {
                    std::ostringstream o;
                    o << std::setprecision(15) << v;
                    return o.str();
                } else if constexpr (std::is_same_v<T, std::string>) {
                    return quote(v);
                } else {
                    std::string s;
                    if constexpr (std::is_same_v<T, Array>) {
                        s = "[";
                        for (auto &x : v) {
                            if (s.size() > 1) {
                                s += ",";
                            }
                            s += x.dump();
                        }
                        return s + "]";
                    } else {
                        s = "{";
                        for (auto &[k, x] : v) {
                            if (s.size() > 1) {
                                s += ",";
                            }
                            s += quote(k) + ":" + x.dump();
                        }
                        return s + "}";
                    }
                }
            },
            value);
    }
};

inline Json summary(std::vector<double> v) {
    require(!v.empty(), "No samples");
    Json a = Json::Array{};
    for (auto x : v) {
        a.push(x);
    }

    std::ranges::sort(v);
    return Json::Object{
        {"median", (v[(v.size() - 1) / 2] + v[v.size() / 2]) / 2},
        {"p95", v[size_t(std::ceil(v.size() * .95)) - 1]},
        {"samples", a}};
}

inline std::string machine() {
    utsname u{};
    uname(&u);
    return std::string(u.sysname) + " " + u.release + " " + u.machine;
}

inline std::string first_line(const std::string &s) {
    return s.substr(0, s.find('\n'));
}

} // namespace script
