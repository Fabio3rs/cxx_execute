#include "cxx_execute.hpp"
#include <csignal>
#include <fcntl.h>
#include <iostream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
} // namespace

int main() {
    using namespace cxx;
    try {
        // 1. Separate stdout and stderr capture.
        {
            auto r = process(ProcessSpec{
                {"/bin/sh", "-c", "echo out_msg; echo err_msg >&2"},
                {},
                false});
            require(r.code == 0, "separate streams exit code");
            require(r.output == "out_msg\n", "stdout mismatch");
            require(r.stderr_output == "err_msg\n", "stderr mismatch");
        }

        // 2. Large simultaneous stdout + stderr without pipe deadlock.
        {
            auto r = process(ProcessSpec{
                {"/bin/sh", "-c",
                 "i=0; while [ $i -lt 4000 ]; do "
                 "echo 'OUT_LINE_0123456789ABCDEF0123456789ABCDEF'; "
                 "echo 'ERR_LINE_0123456789ABCDEF0123456789ABCDEF' >&2; "
                 "i=$((i+1)); done"},
                {},
                false});
            require(r.code == 0, "large output exit code");
            require(r.output.size() > 150000, "large stdout size");
            require(r.stderr_output.size() > 150000, "large stderr size");
        }

        // 3. Concurrent subprocesses with bounded concurrency.
        {
            std::vector<ProcessSpec> specs;
            for (int i = 0; i < 6; ++i) {
                specs.push_back(
                    ProcessSpec{{"/bin/sh", "-c",
                                 "echo item_" + std::to_string(i) +
                                     "; exit " + std::to_string(i % 3)},
                                {},
                                true});
            }
            auto results = run_processes(specs, 2, false);
            require(results.size() == 6, "concurrent result count");
            for (int i = 0; i < 6; ++i) {
                require(results[i].code == (i % 3), "concurrent exit code");
                require(results[i].output ==
                            "item_" + std::to_string(i) + "\n",
                        "concurrent output");
            }
        }

        // 4. Coordinated cancellation on failure.
        {
            auto start = Clock::now();
            std::vector<ProcessSpec> specs{
                {{"/bin/sh", "-c", "sleep 10"}, {}, true},
                {{"/bin/sh", "-c", "exit 7"}, {}, true},
                {{"/bin/sh", "-c", "sleep 10"}, {}, true},
            };
            auto results = run_processes(specs, 3, true);
            auto elapsed_ms =
                std::chrono::duration<double, std::milli>(Clock::now() - start)
                    .count();
            require(elapsed_ms < 3000.0,
                    "coordinated cancellation took too long");
            require(results[1].code == 7, "failing child exit code preserved");
            require(results[0].canceled && results[2].canceled,
                    "sibling children should be marked canceled");
        }

        // 5. Missing executable and empty command handling.
        {
            auto r = process({"/nonexistent/binary/cxx_execute_test"});
            require(r.code == 127, "missing executable returns 127");

            bool threw = false;
            try {
                process(Strings{});
            } catch (const Error &) {
                threw = true;
            }
            require(threw, "empty command throws");
        }

        // 6. Umask 0077 in child while preserving parent umask, plus TMPDIR.
        {
            mode_t orig = ::umask(0022);
            TempDir scratch(fs::temp_directory_path());
            auto r = process(
                {"/bin/sh", "-c", "umask; printf '%s' \"$TMPDIR\""},
                scratch.path);
            mode_t after = ::umask(orig);
            require(after == 0022, "parent umask must be preserved");
            require(r.code == 0, "umask/tmpdir child exit code");
            require(r.output == "0077\n" + scratch.path.string(),
                    "child umask or TMPDIR mismatch");
        }

        // 7. Closed standard file descriptors (0, 1, 2) in isolated child.
        {
            pid_t pid = ::fork();
            require(pid >= 0, "fork for closed-fd test");
            if (pid == 0) {
                ::close(STDIN_FILENO);
                ::close(STDOUT_FILENO);
                ::close(STDERR_FILENO);
                try {
                    auto r = process(ProcessSpec{
                        {"/bin/sh", "-c", "echo ok_out; echo ok_err >&2"},
                        {},
                        false});
                    if (r.code == 0 && r.output == "ok_out\n" &&
                        r.stderr_output == "ok_err\n") {
                        ::_exit(0);
                    }
                } catch (...) {
                }
                ::_exit(1);
            }
            int status = 0;
            require(::waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
                        WEXITSTATUS(status) == 0,
                    "closed standard descriptors test failed");
        }

        // 8. Signal forwarding to active process groups.
        {
            pid_t pid = ::fork();
            require(pid >= 0, "fork for signal test");
            if (pid == 0) {
                install_signals();
                pid_t self = ::getpid();
                pid_t killer = ::fork();
                if (killer == 0) {
                    ::usleep(100000);
                    ::kill(self, SIGTERM);
                    ::_exit(0);
                }
                try {
                    run_processes(
                        {{{"/bin/sh", "-c", "sleep 10"}, {}, true},
                         {{"/bin/sh", "-c", "sleep 10"}, {}, true}},
                        2, false);
                } catch (const Error &e) {
                    int kstat = 0;
                    ::waitpid(killer, &kstat, 0);
                    ::_exit(e.code == 128 + SIGTERM ? 0 : 2);
                }
                ::_exit(1);
            }
            int status = 0;
            require(::waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
                        WEXITSTATUS(status) == 0,
                    "signal forwarding test failed");
        }

        std::cout << "All process tests passed.\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
