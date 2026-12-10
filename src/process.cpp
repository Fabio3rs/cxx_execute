#include "internal.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace cxx {
namespace {
constexpr unsigned kForwardedCount = 4;
constexpr int kForwarded[kForwardedCount] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT};
constexpr auto kCancellationGrace = std::chrono::milliseconds(250);

// Supervising threads forward signals while they still own the child PID.
std::atomic<int> interrupted{0};
static_assert(std::atomic<int>::is_always_lock_free);
bool signals_installed = false;
struct sigaction original_actions[kForwardedCount]{};
sigset_t original_mask{};
std::mutex spawn_mutex;

void signal_handler(int signal) { interrupted.store(signal); }

void restore_signals() {
    if (!signals_installed) {
        return;
    }
    for (unsigned i = 0; i < kForwardedCount; ++i) {
        ::sigaction(kForwarded[i], &original_actions[i], nullptr);
    }
    ::pthread_sigmask(SIG_SETMASK, &original_mask, nullptr);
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
    // Readable once the child exits (Linux 5.3+). Without it, exited children
    // are detected by WNOHANG polling; a blocking waitpid() would stop the
    // draining of the other children's pipes.
    Fd pidfd;
    bool merge_output = true;
    bool signal_sent = false;
    bool exited = false;
    int code = 0;

    bool streams_open() const {
        return stdout_fd.value >= 0 || stderr_fd.value >= 0;
    }
};

Fd open_pidfd(pid_t pid) {
#ifdef SYS_pidfd_open
    // The child is not reaped yet, so its PID cannot have been reused.
    return Fd(static_cast<int>(::syscall(SYS_pidfd_open, pid, 0U)));
#else
    (void)pid;
    return Fd();
#endif
}

// Observe a finished leader without releasing its PID. Descendants may
// still hold the output pipes and need a signal sent to the original group.
void observe_exit(ActiveChild &child) {
    siginfo_t info{};
    while (::waitid(P_PID, child.pid, &info, WEXITED | WNOHANG | WNOWAIT) !=
           0) {
        if (errno == ECHILD) {
            child.pid = -1;
        }
        if (errno != EINTR) {
            throw Error("waitid failed");
        }
    }
    if (info.si_pid != 0) {
        child.exited = true;
        child.code = info.si_status + (info.si_code == CLD_EXITED ? 0 : 128);
        child.pidfd = Fd();
    }
}

void reap(ActiveChild &child) {
    for (;;) {
        if (::waitpid(child.pid, nullptr, 0) == child.pid) {
            child.pid = -1;
            return;
        }
        if (errno != EINTR) {
            throw Error("waitpid failed");
        }
    }
}

// Kills and reaps children that would otherwise outlive an exception.
struct ChildReaper {
    std::vector<ActiveChild> &active;

    ~ChildReaper() {
        for (auto &child : active) {
            if (child.pid > 0) {
                ::kill(-child.pid, SIGKILL);
                try {
                    reap(child);
                } catch (...) {
                }
            }
        }
    }
};

bool drain_fd(int fd, std::string &target,
              const std::function<void(std::string_view)> *sink = nullptr) {
    char buffer[65536];
    for (int reads = 0; reads < 4; ++reads) {
        ssize_t n = ::read(fd, buffer, sizeof buffer);
        if (n > 0) {
            if (sink != nullptr && *sink) {
                (*sink)(std::string_view(buffer, static_cast<std::size_t>(n)));
            } else {
                target.append(buffer, static_cast<std::size_t>(n));
            }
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
    return true;
}

// Spawn a single child process safely using posix_spawnp (no fork/unsafe calls
// in multithreaded contexts). Temporarily sets umask(0077) under spawn_mutex so
// compiler outputs remain private while preserving the caller's umask.
bool spawn_child(const ProcessSpec &spec, std::size_t index, ActiveChild &child,
                 Result &immediate_result) {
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
        ::posix_spawn_file_actions_adddup2(&actions.actions,
                                           spec.merge_output ? out_write.value
                                                             : err_write.value,
                                           STDERR_FILENO) != 0) {
        throw Error("cannot configure subprocess descriptors");
    }
#if defined(__GLIBC__) && __GLIBC_PREREQ(2, 34)
    // Compilers receive only stdin/stdout/stderr: descriptors inherited by
    // the launcher (e.g. from a build tool) are not part of their inputs.
    // The final program, started by execute(), keeps them.
    if (::posix_spawn_file_actions_addclosefrom_np(&actions.actions,
                                                   STDERR_FILENO + 1) != 0) {
        throw Error("cannot configure subprocess descriptors");
    }
#endif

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
    std::vector<std::string> env_storage = spec.environment;
    if (!spec.scratch.empty()) {
        env_storage.push_back("TMPDIR=" + spec.scratch.string());
    }
    auto replaced = [&](std::string_view entry) {
        return std::ranges::any_of(env_storage, [&](const std::string &e) {
            auto name = e.substr(0, e.find('=') + 1);
            return entry.starts_with(name);
        });
    };
    std::vector<char *> envp;
    if (environ != nullptr) {
        for (char **e = environ; *e != nullptr; ++e) {
            if (!replaced(*e)) {
                envp.push_back(*e);
            }
        }
    }
    // Not resized after this point: the pointers stay valid.
    for (auto &entry : env_storage) {
        envp.push_back(entry.data());
    }
    envp.push_back(nullptr);

    pid_t pid = -1;
    int rc = 0;
    {
        std::lock_guard<std::mutex> lock(spawn_mutex);
        mode_t old_umask = ::umask(0077);
        rc = ::posix_spawnp(&pid, argv[0], &actions.actions, &attr.attr,
                            argv.data(), envp.data());
        ::umask(old_umask);
    }

    if (rc != 0) {
        if (rc == ENOENT || rc == ENOTDIR || rc == EACCES || rc == ENOEXEC) {
            immediate_result.code = (rc == ENOENT || rc == ENOTDIR) ? 127 : 126;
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

    child.index = index;
    child.pid = pid;
    child.stdout_fd = std::move(out_read);
    child.stderr_fd = std::move(err_read);
    child.pidfd = open_pidfd(pid);
    child.merge_output = spec.merge_output;
    return true;
}

} // namespace

void check_interrupted() {
    if (const int sig = interrupted.load(); sig != 0) {
        throw Error("interrupted", 128 + sig);
    }
}

void install_signals() {
    ::pthread_sigmask(SIG_SETMASK, nullptr, &original_mask);
    for (unsigned i = 0; i < kForwardedCount; ++i) {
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

static std::vector<Result> supervise(const std::vector<ProcessSpec> &specs,
                                     unsigned max_concurrent,
                                     bool stop_on_failure,
                                     std::stop_token stop) {
    check_interrupted();
    if (stop.stop_requested()) {
        throw TaskCanceled{};
    }
    metrics::count(metrics::Counter::Subprocesses, specs.size());
    metrics::Scope timed(metrics::Timer::Subprocesses);
    std::vector<Result> results(specs.size());
    if (specs.empty()) {
        return results;
    }

    const std::size_t limit =
        max_concurrent == 0 ? specs.size() : std::max(1U, max_concurrent);

    std::vector<ActiveChild> active;
    active.reserve(std::min(limit, specs.size()));
    ChildReaper reaper{active};
    std::size_t next_index = 0;
    std::size_t completed = 0;
    bool cancel_all = false;

    std::optional<Clock::time_point> cancel_deadline;
    bool escalated = false;

    std::vector<pollfd> pfds;
    // {active index, 0 = stdout, 1 = stderr, 2 = pidfd}
    std::vector<std::pair<std::size_t, int>> pfd_map;
    while (completed < specs.size()) {
        while (active.size() < limit && next_index < specs.size() &&
               !cancel_all && interrupted == 0 && !stop.stop_requested()) {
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

        if (interrupted != 0 || cancel_all || stop.stop_requested()) {
            const int caught = interrupted.load();
            const int sig = caught != 0 ? caught : SIGTERM;
            if (!cancel_deadline) {
                cancel_deadline = Clock::now() + kCancellationGrace;
                for (auto &child : active) {
                    ::kill(-child.pid, sig);
                    child.signal_sent = !child.exited || child.code == 0;
                }
            } else if (!escalated && Clock::now() >= *cancel_deadline) {
                for (auto &child : active) {
                    ::kill(-child.pid, SIGKILL);
                }
                escalated = true;
            }
            // Queued work never starts; counting it as complete is required
            // for the loop to finish once the active children are reaped.
            while (next_index < specs.size()) {
                results[next_index].code = 128 + sig;
                results[next_index].canceled = true;
                ++next_index;
                ++completed;
            }
        }

        if (active.empty()) {
            continue;
        }

        pfds.clear();
        pfd_map.clear();
        bool needs_polling = false;
        for (std::size_t i = 0; i < active.size(); ++i) {
            auto &child = active[i];
            if (child.stdout_fd.value >= 0) {
                pfds.push_back({child.stdout_fd.value, POLLIN, 0});
                pfd_map.emplace_back(i, 0);
            }
            if (child.stderr_fd.value >= 0) {
                pfds.push_back({child.stderr_fd.value, POLLIN, 0});
                pfd_map.emplace_back(i, 1);
            }
            if (!child.exited && child.pidfd.value >= 0) {
                pfds.push_back({child.pidfd.value, POLLIN, 0});
                pfd_map.emplace_back(i, 2);
            } else if (!child.exited) {
                needs_polling = true;
            }
        }

        // The timeout bounds the latency of signals handled by other threads
        // and of exit detection without pidfd.
        int ready = ::poll(pfds.data(), pfds.size(), needs_polling ? 5 : 100);
        if (ready < 0 && errno != EINTR) {
            throw Error("poll failed on subprocess pipes");
        }
        for (std::size_t i = 0; ready > 0 && i < pfds.size(); ++i) {
            if ((pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                continue;
            }
            auto [a_idx, stream] = pfd_map[i];
            auto &child = active[a_idx];
            auto &res = results[child.index];
            if (stream == 0) {
                if (!drain_fd(child.stdout_fd.value, res.output,
                              &specs[child.index].stdout_sink)) {
                    child.stdout_fd = Fd();
                }
            } else if (stream == 1) {
                if (!drain_fd(child.stderr_fd.value, res.stderr_output)) {
                    child.stderr_fd = Fd();
                }
            } else {
                observe_exit(child);
            }
        }

        for (std::size_t i = 0; i < active.size();) {
            auto &child = active[i];
            if (!child.exited && child.pidfd.value < 0) {
                observe_exit(child);
            }
            if (child.exited && child.code != 0 && stop_on_failure &&
                !child.signal_sent) {
                cancel_all = true;
            }
            if (escalated) {
                // A descendant outside the supervised group may still own
                // a pipe. Give ready output a final drain before closing it.
                child.stdout_fd = Fd();
                child.stderr_fd = Fd();
            }
            if (!child.exited || child.streams_open() ||
                (cancel_deadline && !escalated) ||
                ((cancel_all || interrupted != 0 || stop.stop_requested()) &&
                 !cancel_deadline)) {
                ++i;
                continue;
            }

            auto &res = results[child.index];
            res.code = child.code;
            res.canceled = child.signal_sent;
            reap(child);

            active.erase(active.begin() + static_cast<std::ptrdiff_t>(i));
            ++completed;
        }
    }

    check_interrupted();
    if (stop.stop_requested()) {
        throw TaskCanceled{};
    }
    return results;
}

std::vector<Result> run_processes(const std::vector<ProcessSpec> &specs,
                                  unsigned max_concurrent,
                                  bool stop_on_failure) {
    return supervise(specs, max_concurrent, stop_on_failure, {});
}

Result process(const ProcessSpec &spec, std::stop_token stop) {
    auto results = supervise({spec}, 1, false, stop);
    return std::move(results.front());
}

Result process(const ProcessSpec &spec) {
    return process(spec, std::stop_token{});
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
