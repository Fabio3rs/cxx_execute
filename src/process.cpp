#include "cxx_execute.hpp"
#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace cxx {
namespace {
constexpr unsigned kForwardedCount = 4;
constexpr int kForwarded[kForwardedCount] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT};
constexpr std::size_t kMaxTrackedPgids = 256;

volatile sig_atomic_t interrupted = 0;
std::array<volatile sig_atomic_t, kMaxTrackedPgids> active_pgids{};
bool signals_installed = false;
struct sigaction original_actions[kForwardedCount]{};
sigset_t original_mask{};
sigset_t forwarded_mask{};
std::mutex spawn_mutex;

void signal_handler(int signal) {
    interrupted = signal;
    for (std::size_t i = 0; i < kMaxTrackedPgids; ++i) {
        pid_t pgid = active_pgids[i];
        if (pgid > 0) {
            ::kill(-pgid, signal);
        }
    }
}

void restore_signals() {
    if (!signals_installed) {
        return;
    }
    for (unsigned i = 0; i < kForwardedCount; ++i) {
        ::sigaction(kForwarded[i], &original_actions[i], nullptr);
    }
    ::sigprocmask(SIG_SETMASK, &original_mask, nullptr);
}

void register_pgid(pid_t pid) {
    for (std::size_t i = 0; i < kMaxTrackedPgids; ++i) {
        if (active_pgids[i] == 0) {
            active_pgids[i] = pid;
            return;
        }
    }
}

void unregister_pgid(pid_t pid) {
    for (std::size_t i = 0; i < kMaxTrackedPgids; ++i) {
        if (active_pgids[i] == pid) {
            active_pgids[i] = 0;
            return;
        }
    }
}

struct SpawnAttr {
    posix_spawnattr_t attr{};
    bool valid = false;

    SpawnAttr() { valid = ::posix_spawnattr_init(&attr) == 0; }
    ~SpawnAttr() {
        if (valid) {
            ::posix_spawnattr_destroy(&attr);
        }
    }
    SpawnAttr(const SpawnAttr &) = delete;
    SpawnAttr &operator=(const SpawnAttr &) = delete;
};

struct SpawnActions {
    posix_spawn_file_actions_t actions{};
    bool valid = false;

    SpawnActions() { valid = ::posix_spawn_file_actions_init(&actions) == 0; }
    ~SpawnActions() {
        if (valid) {
            ::posix_spawn_file_actions_destroy(&actions);
        }
    }
    SpawnActions(const SpawnActions &) = delete;
    SpawnActions &operator=(const SpawnActions &) = delete;
};

std::pair<Fd, Fd> make_pipe() {
    int pipes[2]{-1, -1};
    if (::pipe2(pipes, O_CLOEXEC) != 0) {
        throw Error("cannot create subprocess pipe");
    }
    Fd read_end(pipes[0]);
    Fd write_end(pipes[1]);

    // Keep pipe descriptors separate from potentially closed standard streams.
    for (auto *fd : {&read_end, &write_end}) {
        if (fd->value <= STDERR_FILENO) {
            int replacement = ::fcntl(fd->value, F_DUPFD_CLOEXEC, 3);
            if (replacement < 0) {
                throw Error("cannot relocate subprocess pipe");
            }
            *fd = Fd(replacement);
        }
    }

    int flags = ::fcntl(read_end.value, F_GETFL);
    if (flags < 0 || ::fcntl(read_end.value, F_SETFL, flags | O_NONBLOCK) < 0) {
        throw Error("cannot configure subprocess pipe");
    }
    return {std::move(read_end), std::move(write_end)};
}

struct ActiveChild {
    std::size_t index = 0;
    pid_t pid = -1;
    Fd stdout_fd;
    Fd stderr_fd;
    bool merge_output = true;
    bool signal_sent = false;
};

bool drain_fd(int fd, std::string &target) {
    char buffer[16384];
    for (;;) {
        ssize_t n = ::read(fd, buffer, sizeof buffer);
        if (n > 0) {
            target.append(buffer, static_cast<std::size_t>(n));
            continue;
        }
        if (n == 0) {
            return false; // EOF
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return true; // More data may arrive later.
        }
        return false; // Error: treat as closed.
    }
}

// Spawn a single child process safely using posix_spawnp (no fork/unsafe calls
// in multithreaded contexts). Temporarily sets umask(0077) under spawn_mutex so
// compiler outputs remain private while preserving the caller's umask.
bool spawn_child(const ProcessSpec &spec, std::size_t index,
                 ActiveChild &child, Result &immediate_result) {
    if (spec.args.empty()) {
        throw Error("empty subprocess command");
    }

    auto [out_read, out_write] = make_pipe();
    Fd err_read;
    Fd err_write;
    if (!spec.merge_output) {
        std::tie(err_read, err_write) = make_pipe();
    }

    SpawnActions actions;
    SpawnAttr attr;
    if (!actions.valid || !attr.valid) {
        throw Error("cannot initialize posix_spawn attributes");
    }

    if (::posix_spawn_file_actions_addopen(&actions.actions, STDIN_FILENO,
                                           "/dev/null", O_RDONLY, 0) != 0 ||
        ::posix_spawn_file_actions_adddup2(&actions.actions, out_write.value,
                                           STDOUT_FILENO) != 0 ||
        ::posix_spawn_file_actions_adddup2(
            &actions.actions,
            spec.merge_output ? out_write.value : err_write.value,
            STDERR_FILENO) != 0) {
        throw Error("cannot configure subprocess descriptors");
    }

    short flags = POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF;
    if (signals_installed) {
        flags |= POSIX_SPAWN_SETSIGMASK;
        ::posix_spawnattr_setsigmask(&attr.attr, &original_mask);
    }
    ::posix_spawnattr_setpgroup(&attr.attr, 0);

    sigset_t default_sigs{};
    ::sigemptyset(&default_sigs);
    for (unsigned i = 0; i < kForwardedCount; ++i) {
        if (!signals_installed || original_actions[i].sa_handler != SIG_IGN) {
            ::sigaddset(&default_sigs, kForwarded[i]);
        }
    }
    ::posix_spawnattr_setsigdefault(&attr.attr, &default_sigs);
    ::posix_spawnattr_setflags(&attr.attr, flags);

    std::vector<char *> argv;
    argv.reserve(spec.args.size() + 1);
    for (const auto &arg : spec.args) {
        argv.push_back(const_cast<char *>(arg.c_str()));
    }
    argv.push_back(nullptr);

    // Build child environment without mutating parent environ.
    std::vector<std::string> env_storage;
    std::vector<char *> envp;
    if (environ != nullptr) {
        for (char **e = environ; *e != nullptr; ++e) {
            std::string_view entry(*e);
            if (!spec.scratch.empty() && entry.starts_with("TMPDIR=")) {
                continue;
            }
            envp.push_back(*e);
        }
    }
    if (!spec.scratch.empty()) {
        env_storage.push_back("TMPDIR=" + spec.scratch.string());
        envp.push_back(env_storage.back().data());
    }
    envp.push_back(nullptr);

    pid_t pid = -1;
    int rc = 0;
    {
        std::lock_guard<std::mutex> lock(spawn_mutex);
        sigset_t saved_mask{};
        if (signals_installed) {
            ::pthread_sigmask(SIG_BLOCK, &forwarded_mask, &saved_mask);
        }

        mode_t old_umask = ::umask(0077);
        rc = ::posix_spawnp(&pid, argv[0], &actions.actions, &attr.attr,
                            argv.data(), envp.data());
        ::umask(old_umask);

        if (rc == 0) {
            register_pgid(pid);
        }
        if (signals_installed) {
            ::pthread_sigmask(SIG_SETMASK, &saved_mask, nullptr);
        }
    }

    if (rc != 0) {
        if (rc == ENOENT || rc == ENOTDIR || rc == EACCES || rc == ENOEXEC) {
            immediate_result.code =
                (rc == ENOENT || rc == ENOTDIR) ? 127 : 126;
            const std::string msg =
                "cxx_execute: cannot execute compiler or helper\n";
            if (spec.merge_output) {
                immediate_result.output = msg;
            } else {
                immediate_result.stderr_output = msg;
            }
            return false;
        }
        throw Error("posix_spawnp failed: " + std::string(std::strerror(rc)));
    }

    if (interrupted != 0) {
        ::kill(-pid, interrupted);
    }

    child.index = index;
    child.pid = pid;
    child.stdout_fd = std::move(out_read);
    child.stderr_fd = std::move(err_read);
    child.merge_output = spec.merge_output;
    return true;
}

} // namespace

void check_interrupted() {
    if (interrupted != 0) {
        throw Error("interrupted", 128 + interrupted);
    }
}

void install_signals() {
    ::sigemptyset(&forwarded_mask);
    ::sigprocmask(SIG_SETMASK, nullptr, &original_mask);
    for (unsigned i = 0; i < kForwardedCount; ++i) {
        ::sigaddset(&forwarded_mask, kForwarded[i]);
        struct sigaction action{};
        action.sa_handler = signal_handler;
        ::sigemptyset(&action.sa_mask);
        ::sigaction(kForwarded[i], nullptr, &original_actions[i]);
        if (original_actions[i].sa_handler != SIG_IGN) {
            ::sigaction(kForwarded[i], &action, nullptr);
        }
    }
    signals_installed = true;
}

std::vector<Result> run_processes(const std::vector<ProcessSpec> &specs,
                                  unsigned max_concurrent,
                                  bool stop_on_failure) {
    check_interrupted();
    std::vector<Result> results(specs.size());
    if (specs.empty()) {
        return results;
    }

    const std::size_t limit =
        max_concurrent == 0 ? specs.size() : std::max(1U, max_concurrent);

    std::vector<ActiveChild> active;
    active.reserve(std::min(limit, specs.size()));
    std::size_t next_index = 0;
    std::size_t completed = 0;
    bool cancel_all = false;

    auto terminate_active = [&](int sig) {
        for (auto &child : active) {
            if (!child.signal_sent && child.pid > 0) {
                ::kill(-child.pid, sig);
                child.signal_sent = true;
            }
        }
    };

    while (completed < specs.size()) {
        while (active.size() < limit && next_index < specs.size() &&
               !cancel_all && interrupted == 0) {
            std::size_t idx = next_index++;
            ActiveChild child;
            if (spawn_child(specs[idx], idx, child, results[idx])) {
                active.push_back(std::move(child));
            } else {
                ++completed;
                if (stop_on_failure && results[idx].code != 0) {
                    cancel_all = true;
                }
            }
        }

        if (interrupted != 0) {
            terminate_active(interrupted);
        } else if (cancel_all) {
            terminate_active(SIGTERM);
            while (next_index < specs.size()) {
                results[next_index].code = 128 + SIGTERM;
                results[next_index].canceled = true;
                ++next_index;
                ++completed;
            }
        }

        if (active.empty()) {
            continue;
        }

        std::vector<pollfd> pfds;
        std::vector<std::pair<std::size_t, bool>> pfd_map; // {active_idx, is_err}
        pfds.reserve(active.size() * 2);
        pfd_map.reserve(active.size() * 2);

        for (std::size_t i = 0; i < active.size(); ++i) {
            if (active[i].stdout_fd.value >= 0) {
                pfds.push_back({active[i].stdout_fd.value, POLLIN, 0});
                pfd_map.emplace_back(i, false);
            }
            if (active[i].stderr_fd.value >= 0) {
                pfds.push_back({active[i].stderr_fd.value, POLLIN, 0});
                pfd_map.emplace_back(i, true);
            }
        }

        if (!pfds.empty()) {
            int ready = ::poll(pfds.data(), pfds.size(), 100);
            if (ready < 0 && errno != EINTR) {
                throw Error("poll failed on subprocess pipes");
            }
            if (ready > 0) {
                for (std::size_t i = 0; i < pfds.size(); ++i) {
                    if ((pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                        continue;
                    }
                    auto [a_idx, is_err] = pfd_map[i];
                    auto &child = active[a_idx];
                    auto &res = results[child.index];
                    if (!is_err) {
                        if (!drain_fd(child.stdout_fd.value, res.output)) {
                            child.stdout_fd = Fd();
                        }
                    } else {
                        if (!drain_fd(child.stderr_fd.value,
                                      res.stderr_output)) {
                            child.stderr_fd = Fd();
                        }
                    }
                }
            }
        }

        for (std::size_t i = 0; i < active.size();) {
            auto &child = active[i];
            if (child.stdout_fd.value >= 0 || child.stderr_fd.value >= 0) {
                ++i;
                continue;
            }

            int status = 0;
            while (::waitpid(child.pid, &status, 0) < 0) {
                if (errno != EINTR) {
                    throw Error("waitpid failed");
                }
            }
            {
                std::lock_guard<std::mutex> lock(spawn_mutex);
                unregister_pgid(child.pid);
            }

            auto &res = results[child.index];
            res.code = WIFEXITED(status) ? WEXITSTATUS(status)
                                         : 128 + WTERMSIG(status);
            if (child.signal_sent) {
                res.canceled = true;
            }
            if (stop_on_failure && res.code != 0) {
                cancel_all = true;
            }

            active.erase(active.begin() + static_cast<std::ptrdiff_t>(i));
            ++completed;
        }
    }

    check_interrupted();
    return results;
}

Result process(const ProcessSpec &spec) {
    auto results = run_processes({spec}, 1, false);
    return std::move(results.front());
}

Result process(const Strings &args, const fs::path &scratch) {
    return process(ProcessSpec{args, scratch, true});
}

[[noreturn]] void execute(int fd, const Strings &args) {
    check_interrupted();

    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (const auto &arg : args) {
        argv.push_back(const_cast<char *>(arg.c_str()));
    }
    argv.push_back(nullptr);
    restore_signals();
    ::fexecve(fd, argv.data(), environ);
    throw Error("cannot execute compiled program: " +
                    std::string(std::strerror(errno)),
                126);
}

} // namespace cxx