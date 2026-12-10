#include "cxx_execute.hpp"
#include <atomic>
#include <csignal>
#include <fcntl.h>
#include <iostream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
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
            auto r = process(
                ProcessSpec{{"/bin/sh", "-c", "echo out_msg; echo err_msg >&2"},
                            {},
                            false});
            require(r.code == 0, "separate streams exit code");
            require(r.output == "out_msg\n", "stdout mismatch");
            require(r.stderr_output == "err_msg\n", "stderr mismatch");
        }

        // 1b. Streamed stdout: chunks reach the sink as they are read (none
        //     collected), stderr stays separate; a throwing sink stops the
        //     process instead of draining it.
        {
            std::string streamed;
            std::size_t chunks = 0;
            ProcessSpec spec{{"/bin/sh", "-c",
                              "head -c 3000000 /dev/zero | tr '\\0' x; "
                              "echo err_msg >&2"},
                             {},
                             false};
            spec.stdout_sink = [&](std::string_view data) {
                streamed.append(data);
                ++chunks;
            };
            auto r = process(spec);
            require(r.code == 0, "streamed exit code");
            require(r.output.empty(), "streamed output collected");
            require(streamed.size() == 3000000 &&
                        streamed.find_first_not_of('x') == std::string::npos,
                    "streamed bytes");
            require(chunks > 1, "streamed in chunks");
            require(r.stderr_output == "err_msg\n", "stderr with a sink");

            ProcessSpec endless{{"/bin/sh", "-c", "yes"}, {}, false};
            endless.stdout_sink = [](std::string_view) {
                throw Error("enough");
            };
            bool thrown = false;
            try {
                process(endless);
            } catch (const Error &) {
                thrown = true;
            }
            require(thrown, "throwing sink");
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
                                 "echo item_" + std::to_string(i) + "; exit " +
                                     std::to_string(i % 3)},
                                {},
                                true});
            }
            auto results = run_processes(specs, 2, false);
            require(results.size() == 6, "concurrent result count");
            for (int i = 0; i < 6; ++i) {
                require(results[i].code == (i % 3), "concurrent exit code");
                require(results[i].output == "item_" + std::to_string(i) + "\n",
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
            if (elapsed_ms >= 3000.0) {
                throw std::runtime_error(
                    "coordinated cancellation took too long: " +
                    std::to_string(elapsed_ms) + " ms, codes " +
                    std::to_string(results[0].code) + "/" +
                    std::to_string(results[1].code) + "/" +
                    std::to_string(results[2].code));
            }
            require(results[1].code == 7, "failing child exit code preserved");
            require(results[0].canceled && results[2].canceled,
                    "sibling children should be marked canceled");
        }

        // 5. Missing executable and empty command handling.
        {
            TempDir rendezvous(fs::temp_directory_path());
            auto ready = (rendezvous.path / "ready").string();
            require(::mkfifo(ready.c_str(), 0600) == 0, "cancellation FIFO");
            auto start = Clock::now();
            auto results = run_processes(
                {{{"/bin/sh", "-c",
                   "(trap '' TERM; echo ready > \"$1\"; exec sleep 10) &",
                   "leader", ready},
                  {},
                  true},
                 {{"/bin/sh", "-c", "read -r ready < \"$1\"; exit 7", "failure",
                   ready},
                  {},
                  true}},
                2, true);
            require(Clock::now() - start < std::chrono::seconds(3),
                    "descendant holding a pipe survived cancellation");
            require(results[0].canceled && results[1].code == 7 &&
                        !results[1].canceled,
                    "cancellation preserves the triggering failure");
        }

        // Missing executable and empty command handling.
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
            auto r =
                process({"/bin/sh", "-c", "umask; printf '%s' \"$TMPDIR\""},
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
                    run_processes({{{"/bin/sh", "-c", "sleep 10"}, {}, true},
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

        // 9. Independent callers on several threads share the process table,
        // the signal registry and the umask critical section.
        {
            std::vector<std::thread> threads;
            std::atomic<int> failures{0};
            for (int t = 0; t < 8; ++t) {
                threads.emplace_back([t, &failures] {
                    for (int round = 0; round < 5; ++round) {
                        std::vector<ProcessSpec> specs;
                        for (int i = 0; i < 4; ++i) {
                            specs.push_back(
                                {{"/bin/sh", "-c",
                                  "echo " + std::to_string(t) + "-" +
                                      std::to_string(i) + "; exit " +
                                      std::to_string(i)},
                                 {},
                                 true});
                        }
                        auto results = run_processes(specs, 2, false);
                        for (int i = 0; i < 4; ++i) {
                            if (results[i].code != i ||
                                results[i].output != std::to_string(t) + "-" +
                                                         std::to_string(i) +
                                                         "\n") {
                                ++failures;
                            }
                        }
                    }
                });
            }
            for (auto &thread : threads) {
                thread.join();
            }
            require(failures == 0, "concurrent callers mixed results");
        }

        // 10. Children inherit only stdin/stdout/stderr, even while another
        // thread keeps opening launcher files.
        {
            TempDir scratch(fs::temp_directory_path());
            write_file(scratch.path / "data", std::string(4096, 'x'));
            Lock lock(scratch.path / "held.lock");
            // Simulates a descriptor inherited from whatever started the
            // launcher; compilers must not receive it either.
            Fd inherited(::open("/dev/null", O_RDONLY));
            require(inherited.value > STDERR_FILENO, "inherited descriptor");
            std::atomic<bool> stop{false};
            std::thread reader([&] {
                while (!stop) {
                    (void)read_file(scratch.path / "data");
                    (void)file_hash(scratch.path / "data");
                }
            });
            bool isolated = true;
            for (int i = 0; i < 100 && isolated; ++i) {
                auto r = process({"/bin/sh", "-c", "ls /proc/$$/fd"});
                isolated = r.code == 0 && r.output == "0\n1\n2\n";
            }
            stop = true;
            reader.join();
            require(isolated, "launcher descriptor leaked into a child");
        }

        // 11. A child that closes its streams and keeps running must not stall
        // the draining of a sibling producing large output.
        {
            auto start = Clock::now();
            auto results = run_processes(
                {{{"/bin/sh", "-c", "exec >&- 2>&-; sleep 1; exit 3"},
                  {},
                  true},
                 {{"/bin/sh", "-c",
                   "i=0; while [ $i -lt 20000 ]; do echo "
                   "'0123456789012345678901234567890123456789'; i=$((i+1)); "
                   "done"},
                  {},
                  true}},
                2, false);
            auto elapsed_ms =
                std::chrono::duration<double, std::milli>(Clock::now() - start)
                    .count();
            require(results[0].code == 3, "closed-stream child status");
            require(results[1].code == 0 && results[1].output.size() == 820000,
                    "sibling output incomplete");
            require(elapsed_ms < 5000.0, "closed-stream child stalled others");
        }

        // 12. A spawn failure after other children started kills and reaps
        // them before the exception propagates.
        {
            auto start = Clock::now();
            bool threw = false;
            try {
                // A single argument above MAX_ARG_STRLEN fails with E2BIG.
                run_processes(
                    {{{"/bin/sh", "-c", "sleep 10"}, {}, true},
                     {{"/bin/echo", std::string(200000, 'a')}, {}, true}},
                    2, false);
            } catch (const Error &) {
                threw = true;
            }
            auto elapsed_ms =
                std::chrono::duration<double, std::milli>(Clock::now() - start)
                    .count();
            require(threw, "spawn failure must throw");
            require(elapsed_ms < 3000.0, "running sibling not killed");
            errno = 0;
            require(::waitpid(-1, nullptr, WNOHANG) < 0 && errno == ECHILD,
                    "sibling left unreaped after spawn failure");
        }

        // 13. Exit statuses and terminating signals are preserved.
        {
            auto results =
                run_processes({{{"/bin/sh", "-c", "exit 255"}, {}, true},
                               {{"/bin/sh", "-c", "kill -TERM $$"}, {}, true},
                               {{"/bin/sh", "-c", "kill -KILL $$"}, {}, true}},
                              0, false);
            require(results[0].code == 255, "exit status 255");
            require(results[1].code == 128 + SIGTERM, "SIGTERM status");
            require(results[2].code == 128 + SIGKILL, "SIGKILL status");
            require(!results[1].canceled, "self-signal is not a cancellation");
        }

        // 14. An interrupt reaches every child's process group, including
        // grandchildren, and stops queued work.
        {
            pid_t pid = ::fork();
            require(pid >= 0, "fork for group cancellation test");
            if (pid == 0) {
                install_signals();
                pid_t self = ::getpid();
                pid_t killer = ::fork();
                if (killer == 0) {
                    ::usleep(200000);
                    // Not SIGINT: POSIX shells start background jobs with
                    // SIGINT ignored, so forwarding it would not end them.
                    ::kill(self, SIGTERM);
                    ::_exit(0);
                }
                auto start = Clock::now();
                std::vector<ProcessSpec> specs;
                for (int i = 0; i < 6; ++i) {
                    specs.push_back(
                        {{"/bin/sh", "-c", "sleep 10 & sleep 10; wait"},
                         {},
                         true});
                }
                int code = 1;
                try {
                    run_processes(specs, 4, false);
                } catch (const Error &e) {
                    auto ms = std::chrono::duration<double, std::milli>(
                                  Clock::now() - start)
                                  .count();
                    code = (e.code == 128 + SIGTERM && ms < 3000.0) ? 0 : 2;
                }
                ::waitpid(killer, nullptr, 0);
                errno = 0;
                if (::waitpid(-1, nullptr, WNOHANG) >= 0 || errno != ECHILD) {
                    code = 3;
                }
                ::_exit(code);
            }
            int status = 0;
            require(::waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
                        WEXITSTATUS(status) == 0,
                    "group cancellation test failed");
        }

        std::cout << "All process tests passed.\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
