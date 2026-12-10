#include "build.hpp"
#include "config_file.hpp"
#include "cxx_execute.hpp"
#include "internal.hpp"
#include "sha256.hpp"
#include <algorithm>
#include <atomic>
#include <barrier>
#include <future>
#include <iostream>
#include <limits>
#include <sstream>
#include <sys/stat.h>

namespace {
void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void require(bool condition, const std::string &message) {
    require(condition, message.c_str());
}

} // namespace

int main() {
    using namespace cxx;
    try {
        require(hash("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca4"
                            "95991b7852b855",
                "SHA256 empty");
        require(hash("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9"
                               "cb410ff61f20015ad",
                "SHA256 abc");

        {
            using sha256::Backend;
            using sha256::Hasher;
            const std::pair<std::string, std::string> vectors[] = {
                {"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
                 "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db"
                 "06c1"},
                {std::string(1000000, 'a'),
                 "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc711"
                 "2cd0"}};
            std::vector<Backend> backends{Backend::Portable};
            if (Hasher::supported(Backend::ShaNi)) {
                backends.push_back(Backend::ShaNi);
            }
            for (auto backend : backends) {
                for (const auto &[input, expected] : vectors) {
                    Hasher h(backend);
                    h.update(input);
                    require(sha256::hex(h.finish()) == expected,
                            "SHA-256 reference vector");
                }
            }

            // Every length around block and padding boundaries, fed in
            // irregular chunks, gives the same digest on every backend.
            std::string data;
            for (unsigned i = 0; i < 700; ++i) {
                data.push_back(static_cast<char>((i * 131U) ^ (i >> 3U)));
            }
            for (std::size_t length = 0; length <= data.size(); ++length) {
                std::string expected;
                for (auto backend : backends) {
                    Hasher h(backend);
                    for (std::size_t at = 0, step = 1; at < length;
                         at += step, step = (step * 7) % 67 + 1) {
                        h.update(data.data() + at, std::min(step, length - at));
                    }
                    auto digest = sha256::hex(h.finish());
                    require(expected.empty() || digest == expected,
                            "SHA-256 backends disagree");
                    expected = digest;
                }
                require(expected == hash(std::string_view(data.data(), length)),
                        "chunked and one-shot SHA-256 differ");
            }
        }

        Strings fields{"a\nb", "", std::string("a\0b", 3), "ação"};
        require(unpack(pack(fields)) == fields, "binary serialization");

        bool failed = false;
        try {
            unpack("short");
        } catch (const Error &) {
            failed = true;
        }
        require(failed, "truncated metadata rejected");

        require(split_args(R"(-D'NAME=a b' "x y" a\ b '' '$HOME' $(true))") ==
                    Strings{"-DNAME=a b", "x y", "a b", "", "$HOME", "$(true)"},
                "argument splitting without expansion");
        failed = false;
        try {
            split_args("'bad");
        } catch (const Error &) {
            failed = true;
        }
        require(failed, "unterminated argument rejected");

        require(quote_cpp("a\"\n\\") == R"("a\"\n\\")",
                "C++ filename escaping");

        require(dependencies("target: a\\ b.hpp \\\n c\\#d.hpp "
                             "dollars$$.hpp\na\\ b.hpp:\n") ==
                    Strings{"a b.hpp", "c#d.hpp", "dollars$.hpp"},
                "depfile escapes");

        FileStat stat;
        stat.exists = true;
        stat.device = ~0ULL;
        stat.inode = 1ULL << 40U;
        stat.size = 12345;
        stat.mode = 0100644;
        stat.mtime_sec = -5;
        stat.mtime_nsec = 999999999;
        stat.ctime_sec = 1LL << 40U;
        stat.ctime_nsec = 1;
        require(FileStat::decode(stat.encode()) == stat, "stat round trip");
        require(FileStat::decode(FileStat{}.encode()) == FileStat{},
                "missing stat round trip");
        for (auto bad : {stat.encode().substr(1), stat.encode() + "x",
                         "\x02" + stat.encode().substr(1)}) {
            failed = false;
            try {
                FileStat::decode(bad);
            } catch (const Error &) {
                failed = true;
            }
            require(failed, "malformed stat rejected");
        }

        Manifest manifest;
        manifest.extra = fields;
        manifest.add_record(FileRecord{"file", stat, "link", digest_of("x")});
        manifest.add_record(DirRecord{"dir", stat, "link"});
        require(Manifest::parse(manifest.serialize()).serialize() ==
                    manifest.serialize(),
                "manifest round trip");

        require(volatile_source("__TI\\\nME__", false),
                "spliced volatile macro");

        require(volatile_source("__has_include(\"optional\")", false),
                "negative include query");
        require(!volatile_source("int main() {}", false),
                "ordinary source cacheable");
        // Token pasting: opaque only with an identifier that could start a
        // clock or lookup name, in any non-system file of the unit.
        require(!volatile_source("#define C(a, b) a##b\nint C(v, 1);", false),
                "pasting without special prefixes");
        require(volatile_source("#define C(a, b) a##b\nC(__DA, TE__)", false),
                "pasting can form __DATE__");
        require(volatile_source("#define C(a, b) a%:%:b\nC(__has_, include)",
                                false),
                "digraph pasting can form __has_include");
        require(!volatile_source("#define C(a, b) a##b\n", true),
                "system headers trusted for pasting");
        {
            PreprocessingHazards unit;
            unit.add("#define C(a, b) a##b\n", false, "paste.hpp");
            require(!unit.found(), "pasting alone");
            unit.add("#define P __TIM\n", true, "/usr/include/x.h");
            require(!unit.found(), "system prefixes trusted");
            unit.add("#define P __TIM\n", false, "prefix.hpp");
            require(unit.found() &&
                        unit.reason().find("paste.hpp") != std::string::npos &&
                        unit.reason().find("prefix.hpp") != std::string::npos,
                    "pasting and prefix in different files");
        }

        require(within("/tmp/a/b", "/tmp/a") && !within("/tmp/ab", "/tmp/a"),
                "path containment");

        TempDir temporary(fs::temp_directory_path());
        auto root = temporary.path;
        fs::create_directories(root / "first/sub");
        fs::create_directories(root / "second/sub");
        fs::create_directory_symlink(root / "first/sub", root / "alias");
        require(cxx::absolute(root / "alias/../header.hpp") ==
                    root / "first/header.hpp",
                "symlink before dot-dot");

        {
            // A toolchain's own libc++ is loaded at run time through an
            // rpath; a system one, or another standard library, needs none.
            Compiler c;
            auto lib = root / "toolchain/lib/x86_64-unknown-linux-gnu";
            fs::create_directories(lib);
            write_file(lib / "libc++.modules.json", "{}");
            c.std_module_manifest = (lib / "libc++.modules.json").string();
            require(runtime_library_flags(c).empty(), "no libc++.so.1");
            write_file(lib / "libc++.so.1.0", "");
            fs::create_symlink("libc++.so.1.0", lib / "libc++.so.1");
            require(runtime_library_flags(c) ==
                        Strings{"-Wl,-rpath," + fs::canonical(lib).string()},
                    "toolchain libc++ rpath");
            c.std_module_manifest = "<NOT PRESENT>";
            require(runtime_library_flags(c).empty(), "libstdc++ no rpath");
        }

        write_file(root / "first/sub/header.hpp", "same contents");
        require(file_hash(root / "first/sub/header.hpp") ==
                    hash("same contents"),
                "file and memory digests match");
        fs::create_hard_link(root / "first/sub/header.hpp",
                             root / "second/sub/header.hpp");
        Manifest links;
        links.add_file(root / "alias/header.hpp");
        auto file_only = links;
        links.add_directories({(root / "alias").string() + "/"},
                              root / "excluded");
        bool refreshed = false;
        std::string reason;
        require(links.valid(reason, refreshed),
                "cached canonical paths and trailing separators");

        fs::remove(root / "alias");
        fs::create_directory_symlink(root / "second/sub", root / "alias");
        require(!links.valid(reason, refreshed),
                "symlink retarget invalidates even with hard-linked contents");
        require(!file_only.valid(reason, refreshed),
                "ancestor symlink checked even when file inode is unchanged");

        manifest.add_record(manifest.files().front());
        manifest.add_record(manifest.dirs().front());
        require(Manifest::parse(manifest.serialize()).files().size() == 1 &&
                    manifest.dirs().size() == 1,
                "identical manifest records deduplicated");
        auto other = manifest.files().front();
        other.digest = digest_of("y");
        manifest.add_record(other);
        require(Manifest::parse(manifest.serialize()).files().size() == 2,
                "differing observations of one path are all kept");

        {
            // One read returns the content and records the same digest.
            auto header = root / "first/content.hpp";
            write_file(header, "#define X 1\n");
            Manifest m;
            std::string contents;
            m.add_file(header, &contents);
            require(contents == "#define X 1\n" &&
                        m.files().front().digest == digest_of(contents),
                    "add_file content and digest");
            Manifest reuse;
            reuse.add_file(header, nullptr, &m);
            require(reuse.files() == m.files(), "known digest reused");
        }

        {
            // A FIFO dependency (no writer) is rejected, not waited on.
            auto fifo = root / "first/fifo.hpp";
            require(::mkfifo(fifo.c_str(), 0600) == 0, "mkfifo");
            Manifest m;
            failed = false;
            try {
                m.add_file(fifo);
            } catch (const Error &) {
                failed = true;
            }
            require(failed, "FIFO dependency accepted");
        }

        {
            // More records than the parallel threshold: the parallel and
            // sequential checks agree, including the reported reason.
            auto tree = root / "tree";
            for (int i = 0; i < 40; ++i) {
                for (int j = 0; j < 16; ++j) {
                    fs::create_directories(tree / std::to_string(i) /
                                           std::to_string(j));
                }
            }
            auto header = tree / "7/3/value.hpp";
            write_file(header, "#define VALUE 1\n");
            Manifest m;
            m.add_directories({tree.string()}, root / "excluded");
            m.add_file(header);
            require(m.dirs().size() > 600, "large manifest");
            auto parallel = ExecutionPolicy::from_jobs(4);
            for (const auto &policy : {ExecutionPolicy{}, parallel}) {
                auto copy = m;
                require(copy.valid(reason, refreshed, policy) && !refreshed,
                        "unchanged tree valid");
            }

            // Same content, new metadata: refreshed, not invalid.
            fs::remove(header);
            write_file(header, "#define VALUE 1\n");
            auto refreshed_copy = m;
            fs::create_directory(tree / "7/3/new");
            fs::remove(tree / "7/3/new");
            std::string sequential_reason;
            std::string parallel_reason;
            auto a = m;
            auto b = m;
            require(!a.valid(sequential_reason, refreshed, {}) &&
                        !b.valid(parallel_reason, refreshed, parallel),
                    "changed directory invalidates");
            require(sequential_reason == parallel_reason &&
                        sequential_reason.find("search directory changed") !=
                            std::string::npos,
                    "deterministic reason");

            refreshed_copy.clear_dirs();
            require(refreshed_copy.valid(reason, refreshed, parallel) &&
                        refreshed,
                    "same content after replacement refreshes metadata");
        }

        {
            std::promise<void> compiler_ready;
            auto ready = compiler_ready.get_future();
            bool failed = false;
            const auto start = Clock::now();
            try {
                run_graph(
                    {{}, {}}, 2, [&](std::size_t task, std::stop_token stop) {
                        if (task == 0) {
                            require(ready.wait_for(std::chrono::seconds(3)) ==
                                        std::future_status::ready,
                                    "sibling compiler did not start");
                            throw Error("compiler failed", 7);
                        }
                        ProcessSpec compiler{
                            {"/bin/sh", "-c", "echo ready; exec sleep 10"},
                            {},
                            false};
                        compiler.stdout_sink = [&](std::string_view) {
                            compiler_ready.set_value();
                        };
                        process(compiler, stop);
                    });
            } catch (const Error &e) {
                failed = e.code == 7;
            }
            require(
                failed && Clock::now() - start < std::chrono::seconds(3),
                "graph cancels running compilers and preserves the failure");
        }

        {
            const InputWindow window{12, 100, {}};
            FileStat s{};
            s.exists = true;
            s.mtime_sec = s.ctime_sec = 12;
            s.mtime_nsec = s.ctime_nsec = 99;
            require(!window.touched(s), "both stamps precede the window");
            s.mtime_nsec = 100;
            require(window.touched(s), "mtime on the boundary counts");
            s.mtime_nsec = 99;
            s.ctime_nsec = 100;
            require(window.touched(s), "ctime on the boundary counts");
            s.ctime_sec = 13;
            s.ctime_nsec = 0;
            require(window.touched(s), "a stamp in the next second counts");
            const InputWindow unavailable{0, 0, {}, false};
            require(
                Manifest{}.changed_in(unavailable, {}, false) ==
                    "wall clock changed or was unavailable",
                "unavailable clock prevents publication even without inputs");
        }

        {
            // IncludeLookups: the candidates of the lookups spelled in the
            // files a compilation read, not directory listings.
            auto inc = root / "lookups";
            auto a = inc / "a", b = inc / "b", src = inc / "src";
            fs::create_directories(a);
            fs::create_directories(src);
            fs::create_directories(b / "lib");
            fs::create_directories(inc / "unrelated/deep");
            write_file(b / "lib/x.hpp", "#include \"common.hpp\"\n");
            write_file(b / "common.hpp", "\n");
            const std::string text =
                "// #include <commented.hpp>\n"
                "/* #include <blocked.hpp>\n */\n"
                "#include <lib/x.hpp>\n"
                "#define ALIAS(h) __has_include(h)\n"
                "#define NAME <named.hpp>\n"
                "#if ALIAS(<aliased.hpp>) || __has_include(NAME)\n#endif\n"
                "#if defined(__has_include)\n#endif\n"
                "const char *s = \"__has_include(UNKNOWN)\";\n"
                "int big = 1'000'000; // __has_include(UNKNOWN)\n";
            // These lookup cases exercise path discovery and invalidation.
            const InputWindow stable{
                std::numeric_limits<std::int64_t>::max(), 0, {}};
            IncludeLookups lookups({a.string(), b.string()}, root / "excluded",
                                   false);
            Manifest m;
            lookups.observe_search(m);
            lookups.add_source(src / "main.cpp", text);
            for (const auto &dep : {b / "lib/x.hpp", b / "common.hpp"}) {
                lookups.add_file(dep, read_file(dep));
            }
            lookups.record(m, stable);
            require(lookups.fallback().empty(), "every query resolved");
            std::map<std::string, PathState> probes;
            for (const auto &p : m.probes()) {
                probes[p.path] = p.state;
            }
            auto state = [&](const fs::path &path) {
                auto found = probes.find(path.string());
                return found == probes.end() ? std::optional<PathState>{}
                                             : found->second;
            };
            require(state(a / "lib") == PathState::Absent &&
                        !state(a / "lib/x.hpp"),
                    "a missing component covers the candidates below it");
            require(state(b / "lib/x.hpp") == PathState::File,
                    "found candidate recorded");
            require(state(b / "lib/common.hpp") == PathState::Absent &&
                        state(a / "common.hpp") == PathState::Absent &&
                        state(b / "common.hpp") == PathState::File,
                    "quoted include: includer directory first");
            require(state(a / "aliased.hpp") == PathState::Absent &&
                        state(b / "aliased.hpp") == PathState::Absent,
                    "query through an alias");
            require(state(a / "named.hpp") == PathState::Absent &&
                        state(b / "named.hpp") == PathState::Absent,
                    "query through a macro naming a header");
            require(!state(a / "commented.hpp") && !state(a / "blocked.hpp"),
                    "commented directives ignored");
            require(state(a) == PathState::Directory, "search directory");
            require(m.dirs().empty(), "no traversal");

            // Place the boundary on the observed candidate stamp so the
            // rejection does not depend on how the filesystem stamps writes.
            const auto candidate = b / "lib/x.hpp";
            const auto stamp = file_stat(candidate);
            const auto [sec, nsec] =
                std::max(std::pair{stamp.mtime_sec, stamp.mtime_nsec},
                         std::pair{stamp.ctime_sec, stamp.ctime_nsec});
            bool rejected = false;
            try {
                IncludeLookups during({b.string()}, root / "excluded", false);
                during.add_source(src / "main.cpp", "#include <lib/x.hpp>\n");
                Manifest changed;
                during.record(changed, {sec, nsec, {}});
            } catch (const Error &e) {
                rejected =
                    std::string_view(e.what()).ends_with(candidate.string());
            }
            require(rejected, "include candidate stamped inside the window");

            auto parsed = Manifest::parse(m.serialize());
            require(parsed.probes() == m.probes(), "probes round trip");
            for (const auto &policy :
                 {ExecutionPolicy{}, ExecutionPolicy::from_jobs(4)}) {
                auto copy = parsed;
                require(copy.valid(reason, refreshed, policy),
                        "unchanged lookups valid");
            }
            fs::create_directories(a / "lib");
            write_file(a / "lib/x.hpp", "\n");
            write_file(inc / "unrelated/deep/file.hpp", "\n");
            require(!parsed.valid(reason, refreshed) &&
                        reason ==
                            "include lookup changed: " + (a / "lib").string(),
                    "shadowing header invalidates");
            fs::remove_all(a / "lib");
            require(parsed.valid(reason, refreshed),
                    "unrelated files do not invalidate");

            // A query naming a header through an opaque expression: the
            // search directories are traversed instead.
            IncludeLookups opaque({a.string(), b.string()}, root / "excluded",
                                  false);
            opaque.add_source(src / "main.cpp",
                              "#if __has_include(WRAP(name))\n#endif\n");
            Manifest traversed;
            opaque.record(traversed, stable);
            require(!opaque.fallback().empty() && !traversed.dirs().empty(),
                    "opaque query falls back to traversal");

            // A computed include: dependencies no literal lookup explains
            // get the candidates of their spellings.
            IncludeLookups computed({a.string(), b.string()}, root / "excluded",
                                    false);
            computed.add_source(src / "main.cpp", "#include PICK(x)\n");
            computed.add_file(b / "lib/x.hpp", "\n");
            Manifest derived;
            computed.record(derived, stable);
            bool covered = false;
            for (const auto &p : derived.probes()) {
                covered |= p.path == (a / "lib").string() ||
                           p.path == (src / "lib").string();
            }
            require(covered && computed.fallback().empty(),
                    "computed include bounded by its result");
        }

        {
            CompilerCapabilities caps;
            caps.pch = Capability::Available;
            caps.linker_depfiles = Capability::Unavailable;
            caps.pch_with_modules = Capability::Available;
            require(CompilerCapabilities::decode(caps.encode()) == caps,
                    "capabilities round trip");
            // Records written before a capability existed decode it as
            // Unknown.
            auto prefix = caps.encode().substr(0, 3);
            auto decoded = CompilerCapabilities::decode(prefix);
            require(decoded.linker_depfiles == Capability::Unavailable &&
                        decoded.pch_with_modules == Capability::Unknown,
                    "capabilities decode older records");
            failed = false;
            try {
                CompilerCapabilities::decode("\x07");
            } catch (const Error &) {
                failed = true;
            }
            require(failed, "invalid capability rejected");
        }

        {
            auto policy = ExecutionPolicy::from_jobs(4);
            require(policy.max_workers == 4 && policy.max_subprocesses == 4,
                    "explicit jobs");
            auto automatic = ExecutionPolicy::from_jobs(0);
            require(automatic.max_workers >= 1 &&
                        automatic.max_workers <=
                            ExecutionPolicy::kAutoJobsLimit,
                    "automatic jobs bounded");

            std::vector<int> seen(1000, 0);
            std::atomic<int> active{0};
            std::atomic<int> peak{0};
            parallel_for(policy, seen.size(), [&](std::size_t i) {
                int now = ++active;
                int old = peak.load();
                while (now > old && !peak.compare_exchange_weak(old, now)) {
                }
                // Nested calls run inline on the worker.
                parallel_for(policy, 8, [&](std::size_t) {
                    int nested = active.load();
                    int previous = peak.load();
                    while (nested > previous &&
                           !peak.compare_exchange_weak(previous, nested)) {
                    }
                });
                ++seen[i];
                --active;
            });
            require(std::ranges::all_of(seen, [](int n) { return n == 1; }),
                    "every index runs exactly once");
            require(peak <= 4, "concurrency bounded by max_workers");

            for (int round = 0; round < 50; ++round) {
                std::string message;
                try {
                    parallel_for(policy, 64, [](std::size_t i) {
                        if (i == 5 || i == 40) {
                            throw Error("index " + std::to_string(i));
                        }
                    });
                } catch (const Error &e) {
                    message = e.what();
                }
                require(message == "index 5", "lowest failing index reported");
            }

            std::atomic<int> calls{0};
            parallel_for(ExecutionPolicy::from_jobs(1), 10,
                         [&](std::size_t) { ++calls; });
            require(calls == 10, "sequential policy");
        }

        {
            // Collection never removes a metadata temporary whose writer
            // still holds the key's lock; abandoned ones are removed.
            TempDir home(fs::temp_directory_path());
            ::setenv("XDG_CACHE_HOME", home.path.c_str(), 1);
            Cache cache;
            Log log;
            auto pending = cache.root / "metadata" / "compiler-abc.tmp-123456";
            write_file(pending, "partial");
            {
                Lock writer(cache.lock_path("compiler-abc"));
                cache.clean(0, true, log);
                require(fs::exists(pending), "in-flight temporary removed");
            }
            cache.clean(0, true, log);
            require(!fs::exists(pending), "abandoned temporary retained");
            ::unsetenv("XDG_CACHE_HOME");
        }

        {
            // Artifact identities isolate toolchains, flags and inputs.
            auto tc_a = hash("toolchain-a");
            auto tc_b = hash("toolchain-b");
            auto id = artifact_identity(ArtifactKind::ObjectFile, tc_a, {"-O2"},
                                        hash("inputs"));
            require(id != artifact_identity(ArtifactKind::ObjectFile, tc_b,
                                            {"-O2"}, hash("inputs")) &&
                        id != artifact_identity(ArtifactKind::ObjectFile, tc_a,
                                                {"-O0"}, hash("inputs")) &&
                        id != artifact_identity(ArtifactKind::ModuleInterface,
                                                tc_a, {"-O2"},
                                                hash("inputs")) &&
                        id != artifact_identity(ArtifactKind::ObjectFile, tc_a,
                                                {"-O2"}, hash("inputs"),
                                                {hash("module")}),
                    "artifact identity isolation");

            TempDir temporary(fs::temp_directory_path());
            auto workspace = temporary.path / "project";
            fs::create_directories(workspace);
            write_file(workspace / "input.hpp", "int x;\n");

            // Lazy: constructing a store touches nothing.
            auto store = ArtifactStore::workspace(workspace);
            require(!store.exists() &&
                        store.root() == workspace / ".cxxexecute",
                    "workspace store created eagerly");
            require(!ArtifactStore::workspace(workspace)
                            .lookup(ArtifactKind::ObjectFile, tc_a, id)
                            .has_value() &&
                        !store.exists(),
                    "lookup created the store");

            {
                // All callers must enter a new store while the others
                // keep their shared leases, just as build workers do.
                auto fresh = ArtifactStore::workspace(temporary.path);
                constexpr int workers = 8;
                std::barrier start(workers);
                std::promise<void> release;
                auto unlocked = release.get_future().share();
                std::vector<std::future<void>> acquired, jobs;
                for (int i = 0; i < workers; ++i) {
                    std::promise<void> ready;
                    acquired.push_back(ready.get_future());
                    jobs.push_back(
                        std::async(std::launch::async,
                                   [&, ready = std::move(ready)]() mutable {
                                       start.arrive_and_wait();
                                       auto lock = fresh.lock_store(true);
                                       ready.set_value();
                                       unlocked.wait();
                                   }));
                }
                const auto deadline = Clock::now() + std::chrono::seconds(3);
                const bool all_acquired =
                    std::ranges::all_of(acquired, [&](auto &f) {
                        return f.wait_until(deadline) ==
                               std::future_status::ready;
                    });
                release.set_value();
                for (auto &job : jobs) {
                    job.get();
                }
                require(all_acquired, "concurrent first workspace leases");
            }

            Artifact object;
            object.kind = ArtifactKind::ObjectFile;
            object.toolchain = tc_a;
            object.identity = id;
            object.flags = {"-O2"};
            object.requires_artifacts = {hash("module")};
            object.inputs.add_file(workspace / "input.hpp");
            store.publish(object, [](const fs::path &out) {
                write_file(out, "object code");
            });
            for (const auto *name : {"objects", "modules", "pch", "deps", "bin",
                                     "metadata", "temporary", "locks"}) {
                struct stat st{};
                require(::lstat((store.root() / name).c_str(), &st) == 0 &&
                            S_ISDIR(st.st_mode) && (st.st_mode & 0777) == 0700,
                        "store directory layout");
            }
            require(read_file(store.root() / ".gitignore").ends_with("*\n"),
                    "store .gitignore");
            require(object.path.parent_path() ==
                            store.path_of(object).parent_path() &&
                        object.path.filename().string().starts_with(id + "-") &&
                        object.path.parent_path().filename() ==
                            tc_a.substr(0, 16) &&
                        read_file(object.path) == "object code",
                    "artifact published at its path");
            require(fs::is_empty(store.root() / "temporary"),
                    "publication left a temporary");

            auto found = store.lookup(ArtifactKind::ObjectFile, tc_a, id);
            require(found && found->path == object.path &&
                        found->flags == object.flags &&
                        found->requires_artifacts == object.requires_artifacts,
                    "artifact lookup");
            require(!store.lookup(ArtifactKind::ObjectFile, tc_b, id),
                    "lookup ignores the toolchain");
            // Validation strength: Direct evidence never serves External.
            require(!store.lookup(ArtifactKind::ObjectFile, tc_a, id, {},
                                  ValidationPolicy::External) &&
                        !store.acquire(ArtifactKind::ObjectFile, tc_a, id, {},
                                       ValidationPolicy::External),
                    "direct artifact served a strict lookup");
            require(Artifact::parse(object.serialize()).identity == id,
                    "artifact record round trip");

            // An input change or a modified artifact invalidates it.
            atomic_write(workspace / "input.hpp", "int y;\n");
            require(!store.lookup(ArtifactKind::ObjectFile, tc_a, id),
                    "stale input accepted");
            atomic_write(workspace / "input.hpp", "int x;\n");
            object.inputs = {};
            object.inputs.add_file(workspace / "input.hpp");
            object.validation = ValidationPolicy::External;
            store.publish(object,
                          [](const fs::path &out) { write_file(out, "v2"); });
            require(
                store.lookup(ArtifactKind::ObjectFile, tc_a, id).has_value() &&
                    store.lookup(ArtifactKind::ObjectFile, tc_a, id, {},
                                 ValidationPolicy::External),
                "republication (external evidence serves both)");
            object.validation = ValidationPolicy::Direct;
            atomic_write(object.path, "tampered");
            require(!store.lookup(ArtifactKind::ObjectFile, tc_a, id),
                    "modified artifact accepted");

            // Eviction skips a leased artifact (one in use by a build).
            {
                object.inputs = {};
                object.inputs.add_file(workspace / "input.hpp");
                auto published = store.publish(
                    object, [](const fs::path &out) { write_file(out, "v3"); });
                require(published.artifact.path == object.path &&
                            published.entry && published.store,
                        "publication lease");
                auto lease = store.acquire(ArtifactKind::ObjectFile, tc_a, id);
                require(lease && lease->artifact.path == object.path,
                        "lease acquired");
                auto entries = store.stored();
                auto entry = std::ranges::find_if(entries, [&](const auto &e) {
                    return e.lock_name == "object-" + id;
                });
                require(entry != entries.end() && entry->path == object.path &&
                            entry->size > 2,
                        "stored artifact listed");
                published = {};
                require(!store.evict(*entry) && fs::exists(object.path),
                        "leased artifact evicted");
                lease.reset();
                require(store.evict(*entry) && !fs::exists(object.path) &&
                            !store.lookup(ArtifactKind::ObjectFile, tc_a, id),
                        "eviction");
                require(!store.acquire(ArtifactKind::ObjectFile, tc_a, id),
                        "lease of an evicted artifact");
                require(!ArtifactStore::workspace(temporary.path / "none")
                             .acquire(ArtifactKind::ObjectFile, tc_a, id),
                        "lease without a store");
            }

            // A lease keeps the generation it acquired: republishing the
            // identity (an edited header changes the bytes, not the
            // identity) never replaces the file a consumer reads. The
            // superseded generation goes once nobody leases it.
            {
                // As a build does: a fresh record of the inputs each time.
                auto publish = [&](const std::string &text) {
                    object.inputs = {};
                    object.inputs.add_file(workspace / "input.hpp");
                    return store.publish(object, [&](const fs::path &out) {
                        write_file(out, text);
                    });
                };
                publish("gen-1");
                auto lease = store.acquire(ArtifactKind::ObjectFile, tc_a, id);
                require(lease && read_file(lease->artifact.path) == "gen-1",
                        "generation leased");
                const auto first = lease->artifact.path;
                publish("gen-2");
                require(fs::exists(first) && read_file(first) == "gen-1",
                        "republication replaced a leased artifact");
                auto current = store.lookup(ArtifactKind::ObjectFile, tc_a, id);
                require(current && current->path != first &&
                            read_file(current->path) == "gen-2",
                        "republication not visible");
                auto stale = [&] {
                    auto entries = store.stored();
                    auto e = std::ranges::find_if(entries, [&](const auto &s) {
                        return s.path == first;
                    });
                    return e == entries.end()
                               ? std::optional<StoredArtifact>()
                               : std::optional<StoredArtifact>(*e);
                };
                require(stale() && !store.evict(*stale()) && fs::exists(first),
                        "superseded leased generation");
                lease.reset();
                require(store.evict(*stale()) && !fs::exists(first) &&
                            !stale() &&
                            store.lookup(ArtifactKind::ObjectFile, tc_a, id),
                        "superseded generation collected");
                // Unleased: the previous generation goes at publication.
                const auto second = current->path;
                publish("gen-3");
                require(
                    !fs::exists(second) &&
                        read_file(
                            store.lookup(ArtifactKind::ObjectFile, tc_a, id)
                                ->path) == "gen-3",
                    "unleased generation kept");
                // Same bytes, same generation.
                auto same = publish("gen-3");
                require(
                    same.artifact.path ==
                        store.lookup(ArtifactKind::ObjectFile, tc_a, id)->path,
                    "identical republication");
                same = {};

                const auto snapshot = store.stored().front();
                auto leased = store.acquire(ArtifactKind::ObjectFile, tc_a, id);
                publish("gen-4");
                auto entries = store.stored();
                auto marker = std::ranges::find_if(entries, [&](const auto &e) {
                    return e.path == snapshot.path &&
                           e.metadata != snapshot.metadata;
                });
                require(marker != entries.end(), "superseded marker listed");
                leased.reset();
                require(
                    !store.evict(snapshot) &&
                        store.lookup(ArtifactKind::ObjectFile, tc_a, id),
                    "stale eviction snapshot cannot remove current metadata");

                publish("gen-3");
                require(!store.evict(*marker) && fs::exists(snapshot.path) &&
                            store.lookup(ArtifactKind::ObjectFile, tc_a, id),
                        "old marker cannot evict a republished generation");
            }

            // A failed production publishes nothing and leaves no temporary.
            Artifact failing = object;
            failing.identity = hash("failing");
            failing.inputs = {};
            failed = false;
            try {
                store.publish(failing, [](const fs::path &) {
                    throw Error("compiler failed");
                });
            } catch (const Error &) {
                failed = true;
            }
            require(failed &&
                        std::ranges::none_of(
                            fs::directory_iterator(
                                store.path_of(failing).parent_path()),
                            [&](const auto &e) {
                                return e.path().filename().string().starts_with(
                                    failing.identity);
                            }) &&
                        fs::is_empty(store.root() / "temporary"),
                    "failed publication");

            // Keys are hex digests: nothing can name a path elsewhere.
            failing.identity = "../../escape";
            failed = false;
            try {
                (void)store.path_of(failing);
            } catch (const Error &) {
                failed = true;
            }
            require(failed, "path traversal through an identity");

            // Abandoned temporaries go; one whose writer holds the lock
            // stays.
            auto abandoned = store.root() / "temporary" /
                             ("object-" + hash("gone") + ".tmp-abcdef");
            auto active =
                store.root() / "temporary" / ("object-" + id + ".tmp-123456");
            write_file(abandoned, "x");
            write_file(active, "x");
            {
                Lock writer(store.lock_path(object));
                store.collect_temporaries();
            }
            require(!fs::exists(abandoned) && fs::exists(active),
                    "temporary collection");

            // Removal: refused while a publication holds the store, and
            // for anything that is not a store.
            {
                auto publishing = store.lock_store();
                failed = false;
                try {
                    store.remove();
                } catch (const Error &) {
                    failed = true;
                }
                require(failed && store.exists(), "store removed while in use");
            }
            store.remove();
            require(!store.exists() && fs::exists(workspace / "input.hpp"),
                    "store removal");

            fs::create_directories(workspace / ".cxxexecute");
            ::chmod((workspace / ".cxxexecute").c_str(), 0700);
            write_file(workspace / ".cxxexecute/.gitignore", "*\n");
            write_file(workspace / ".cxxexecute/keep", "user data");
            failed = false;
            try {
                store.remove();
            } catch (const Error &) {
                failed = true;
            }
            require(failed && fs::exists(workspace / ".cxxexecute/keep"),
                    "removed a directory that is not a store");
            fs::remove_all(workspace / ".cxxexecute");

            // A symlinked store is refused, and its target left untouched.
            auto elsewhere = temporary.path / "elsewhere";
            fs::create_directories(elsewhere);
            ::chmod(elsewhere.c_str(), 0700);
            fs::create_directory_symlink(elsewhere, workspace / ".cxxexecute");
            failed = false;
            try {
                store.ensure();
            } catch (const Error &) {
                failed = true;
            }
            require(failed && fs::is_empty(elsewhere), "symlinked store used");
            fs::remove(workspace / ".cxxexecute");

            // A store directory accessible to others is refused.
            fs::create_directories(workspace / ".cxxexecute");
            ::chmod((workspace / ".cxxexecute").c_str(), 0755);
            failed = false;
            try {
                store.ensure();
            } catch (const Error &) {
                failed = true;
            }
            require(failed, "non-private store used");
        }

        {
            // Standard library modules installed by root (a distribution's
            // libc++) are toolchain files: trusted, unlike another user's.
            const fs::path installed =
                "/usr/lib/llvm-18/lib/libc++.modules.json";
            struct stat st{};
            if (::stat(installed.c_str(), &st) == 0 && st.st_uid == 0) {
                TempDir temporary(fs::temp_directory_path());
                Compiler compiler;
                compiler.family = "clang";
                compiler.command = {"clang++"};
                compiler.compile_flags = {"-stdlib=libc++"};
                // As -print-library-module-manifest-path printed it, during
                // the toolchain's discovery.
                compiler.std_module_manifest = installed.string();
                std::string why;
                auto units = standard_library_modules(compiler, why);
                require(units.size() == 2 && why.empty() &&
                            units[0].provides == Strings{"std"} &&
                            units[1].imports == Strings{"std"},
                        "root-owned standard library modules refused: " + why);

                // Writable by others: refused, and the reason says so.
                auto manifest = temporary.path / "libc++.modules.json";
                write_file(manifest, read_file(installed));
                ::chmod(manifest.c_str(), 0666);
                compiler.std_module_manifest = manifest.string();
                require(standard_library_modules(compiler, why).empty() &&
                            why.find("not a trusted toolchain file") !=
                                std::string::npos,
                        "untrusted module manifest: " + why);
                compiler.std_module_manifest = "<NOT PRESENT>";
                require(standard_library_modules(compiler, why).empty() &&
                            why.find("not installed") != std::string::npos,
                        "missing module manifest: " + why);
                compiler.std_module_manifest.clear();
                require(standard_library_modules(compiler, why).empty() &&
                            why.find("does not support") != std::string::npos,
                        "unsupported option: " + why);
                // The manifest decides, not the flags: a Clang configured
                // for libc++ by default needs no -stdlib.
                compiler.compile_flags = {};
                compiler.std_module_manifest = installed.string();
                require(standard_library_modules(compiler, why).size() == 2,
                        "default libc++ refused: " + why);
                compiler.family = "gcc";
                require(standard_library_modules(compiler, why).empty() &&
                            why.find("GCC") != std::string::npos,
                        "GCC: " + why);
            }
        }

        {
            // Metrics: nothing is recorded until enabled; then counters and
            // timers accumulate and are reported, never in the "<stage>:
            // <n> ms" form of --timings.
            std::ostringstream quiet;
            metrics::count(metrics::Counter::FilesHashed, 5);
            metrics::report(quiet, 1.0);
            require(quiet.str().empty(), "metrics reported while disabled");
            metrics::enable();
            metrics::count(metrics::Counter::FilesHashed, 3);
            metrics::count(metrics::Counter::BytesHashed, 2 * 1048576);
            {
                metrics::Scope timed(metrics::Timer::Hashing);
            }
            std::ostringstream out;
            metrics::report(out, 10.0);
            require(out.str().find("Metric files hashed: 3, 2.000 MiB") !=
                            std::string::npos &&
                        out.str().find(" ms\n") != std::string::npos &&
                        out.str().find("Metric launcher own time") !=
                            std::string::npos,
                    "metrics report: " + out.str());
        }

        {
            // Configuration strings: what quote writes, scalar reads back,
            // and value_extent ends the value before a trailing comment.
            for (const std::string text :
                 {"", "plain", "a \"b\" c", "back\\slash", "tab\tnl\ncr\r",
                  "# not a comment", "'single'", "x = y", "ação"}) {
                auto written = config::quote(text);
                require(config::scalar(written) == text,
                        "config quote round trip: " + written);
                auto line = written + "   # comment \"x\"";
                require(config::value_extent(line) == written.size(),
                        "config value extent: " + line);
                Strings list{text, "-DX=" + text};
                auto array = "[" + config::quote(list[0]) + ", " +
                             config::quote(list[1]) + "]";
                require(config::array(array + " # c") == list,
                        "config array round trip: " + array);
                require(config::value_extent(array + "#c") == array.size(),
                        "config array extent");
            }
            require(config::value_extent("auto  # c") == 4,
                    "config bare word extent");
            require(config::value_extent("'a#b' # c") == 5,
                    "config literal string extent");
        }

        std::cout << "unit tests passed\n";
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
