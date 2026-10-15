#include "cxx_execute.hpp"
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace cxx {
namespace {
volatile sig_atomic_t child_pid = 0;
volatile sig_atomic_t interrupted = 0;
constexpr int forwarded[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT};

struct sigaction original[4]{};
sigset_t original_mask;

void signal_handler(int signal) {
    interrupted = signal;
    if (child_pid > 0) {
        ::kill(-child_pid, signal);
    }
}

void restore() {
    for (unsigned i = 0; i < 4; ++i) {
        ::sigaction(forwarded[i], &original[i], nullptr);
    }
    ::sigprocmask(SIG_SETMASK, &original_mask, nullptr);
}

} // namespace

void check_interrupted() {
    if (interrupted != 0) {
        throw Error("interrupted", 128 + interrupted);
    }
}

void install_signals() {
    ::sigprocmask(SIG_SETMASK, nullptr, &original_mask);
    for (unsigned i = 0; i < 4; ++i) {
        struct sigaction action{};
        action.sa_handler = signal_handler;
        ::sigemptyset(&action.sa_mask);
        ::sigaction(forwarded[i], nullptr, &original[i]);
        if (original[i].sa_handler != SIG_IGN) {
            ::sigaction(forwarded[i], &action, nullptr);
        }
    }
}

Result process(const Strings &args, const fs::path &scratch) {
    if (args.empty()) {
        throw Error("empty subprocess command");
    }
    if (interrupted != 0) {
        throw Error("interrupted", 128 + interrupted);
    }

    int pipes[2];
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

    std::vector<char *> argv;
    for (const auto &arg : args) {
        argv.push_back(const_cast<char *>(arg.c_str()));
    }
    argv.push_back(nullptr);

    auto pid = ::fork();
    if (pid < 0) {
        throw Error("fork failed");
    }
    if (pid == 0) {
        ::setpgid(0, 0);
        restore();
        ::umask(0077); // Compiler outputs must remain private; parent/script
                       // umask is unchanged.
        int null = ::open("/dev/null", O_RDONLY);
        if (null < 0 || ::dup2(null, STDIN_FILENO) < 0 ||
            ::dup2(write_end.value, STDOUT_FILENO) < 0 ||
            ::dup2(write_end.value, STDERR_FILENO) < 0) {
            ::_exit(126);
        }
        if (null > 2) {
            ::close(null);
        }
        if (!scratch.empty()) {
            ::setenv("TMPDIR", scratch.c_str(), 1);
        }

        ::execvp(argv[0], argv.data());
        const char *message =
            "cxx_execute: cannot execute compiler or helper\n";
        const int failure = errno;
        const auto ignored =
            ::write(STDERR_FILENO, message, std::strlen(message));
        (void)ignored;
        ::_exit(failure == ENOENT ? 127 : 126);
    }

    ::setpgid(pid, pid);
    child_pid = pid;
    if (interrupted != 0) {
        ::kill(-pid, interrupted);
    }

    write_end = Fd();
    Result result;
    char buffer[16384];
    for (;;) {
        auto n = ::read(read_end.value, buffer, sizeof buffer);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        result.output.append(buffer, static_cast<std::size_t>(n));
    }

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            throw Error("waitpid failed");
        }
    }
    child_pid = 0;
    if (interrupted != 0) {
        throw Error("interrupted", 128 + interrupted);
    }

    result.code =
        WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    return result;
}

[[noreturn]] void execute(int fd, const Strings &args) {
    if (interrupted != 0) {
        throw Error("interrupted", 128 + interrupted);
    }

    std::vector<char *> argv;
    for (const auto &arg : args) {
        argv.push_back(const_cast<char *>(arg.c_str()));
    }
    argv.push_back(nullptr);
    restore();
    ::fexecve(fd, argv.data(), environ);
    throw Error("cannot execute compiled program: " +
                    std::string(std::strerror(errno)),
                126);
}

} // namespace cxx
