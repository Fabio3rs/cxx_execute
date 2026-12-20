#!/usr/bin/env -S cxx_execute
// Integration tests of the configuration layers (global, the directory's
// .cxx.conf, script.cpp.cxx.conf) and of --dump-config, --save-config and
// --edit-config: round trips, precedence, creation and updates that keep
// other settings and comments, relative paths, automatic policies, scripts
// sharing a directory, atomic failures, and that administrative operations
// never run a compiler, scanner or pkg-config.
#include <algorithm>
#include <future>
#include <sys/stat.h>

#include "../tools/script_support.hpp"

using namespace script;

std::string exe;
std::string compiler; // g++ or clang++ from PATH

struct Fixture {
    Temp temp;
    fs::path root = temp.path, project = root / "project",
             global = root / "config/cxx_execute/config.conf";
    Env env = isolated(root);

    Fixture() {
        fs::create_directories(project);
        // Edited copies (kept when an edit is refused) stay in the fixture.
        fs::create_directories(root / "tmp");
        env["TMPDIR"] = (root / "tmp").string();
    }

    fs::path script(const std::string &name,
                    const std::string &text = "int main(){return 0;}\n") {
        auto p = project / name;
        write(p, text);
        return p;
    }

    // cxx_execute with args, from cwd (default: the project).
    Result cli(const Args &args, int code = 0, Env overrides = {},
               const fs::path &cwd = {}) {
        Args cmd = {exe};
        cmd.insert(cmd.end(), args.begin(), args.end());
        auto e = env;
        for (auto &[k, v] : overrides) {
            e[k] = v;
        }
        auto r = run(cmd, e, cwd.empty() ? project : cwd);
        require(r.code == code, "Expected exit " + std::to_string(code) +
                                    ", got " + std::to_string(r.code) +
                                    " for " + args.front() + "\n" + r.out +
                                    r.err);
        return r;
    }

    // Runs a script: its exit status is the value under test.
    int value(const fs::path &p, Args flags = {}, Env overrides = {},
              const fs::path &cwd = {}) {
        Args cmd = {exe, "--compiler", compiler};
        cmd.insert(cmd.end(), flags.begin(), flags.end());
        cmd.push_back(p.string());
        auto e = env;
        for (auto &[k, v] : overrides) {
            e[k] = v;
        }
        return run(cmd, e, cwd.empty() ? project : cwd).code;
    }
};

// The lines that are not comments: what a dump means to the parser.
std::string values(const std::string &text) {
    std::string out;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        auto at = line.find("  #");
        if (line.empty() || line[0] == '#') {
            continue;
        }
        out += line.substr(0, at) + '\n';
    }
    return out;
}

void same(const std::string &a, const std::string &b, const std::string &what) {
    require(a == b, what + ":\n--- expected\n" + b + "--- got\n" + a);
}

using Test = std::pair<std::string, std::function<void(Fixture &)>>;

int main(int argc, char **argv) {
    if (argc != 2 && argc != 3) {
        std::cerr << "Usage: config_integration.cpp <cxx_execute> [filter]\n";
        return 2;
    }
    exe = fs::absolute(argv[1]);
    for (const auto *name : {"g++", "clang++"}) {
        if (compiler = which(name); !compiler.empty()) {
            break;
        }
    }
    if (compiler.empty()) {
        std::cerr << "GCC or Clang required\n";
        return 1;
    }

    std::vector<Test> tests = {
        {"configured_cache_directory",
         [](Fixture &f) {
             auto p = f.script("p.cpp");
             auto conf = f.project / ".cxx.conf";
             auto local = f.project / "nested/local-cache";
             auto script_cache = f.project / "script-cache";
             auto override_cache = f.root / "cli-cache";
             write(f.global, "cache_dir = \"global-cache\"\n");
             write(conf, "cache_dir = \"nested/local-cache\"\n");
             require(f.value(p, {}, {}, f.root) == 0, "run with local cache");
             require(fs::exists(local / "binaries"), "local cache root");
             require(!fs::exists(f.root / "cache"), "default cache accessed");
             require(!fs::exists(f.global.parent_path() / "global-cache"),
                     "global cache accessed");
             write(p.string() + ".cxx.conf", "cache_dir = \"script-cache\"\n");
             require(f.value(p) == 0, "run with script cache");
             contains(f.cli({"--script", p.string(), "cache", "stats"}).out,
                      "binaries: 1 files");
             f.cli({"--script", p.string(), "cache", "clean"});
             require(fs::is_empty(script_cache / "binaries"),
                     "script cache was not cleaned");
             require(!fs::is_empty(local / "binaries"),
                     "clean also reached local cache");
             require(f.value(p, {"--cache-dir=cli-cache"}, {}, f.root) == 0,
                     "run with CLI override");
             require(fs::exists(override_cache / "binaries"), "CLI cache root");

             f.cli({"--save-config", "--cache-dir", "saved-cache"});
             contains(f.cli({"--dump-config"}).out,
                      "cache_dir = \"saved-cache\"");
             contains(f.cli({"--dump-config=effective"}).out,
                      "cache_dir = \"" + (f.project / "saved-cache").string() +
                          "\"");
             require(!fs::exists(f.project / "saved-cache"),
                     "config operations initialized cache");
             f.cli({"--unset-config=cache_dir"});
             contains(f.cli({"--dump-config=effective"}).out,
                      (f.global.parent_path() / "global-cache").string());
             f.cli({"--cache-dir=", "cache", "stats"}, 2);
             write(conf, "cache_dir = \"\"\n");
             contains(f.cli({"--dump-config=effective"}, 2).err,
                      "cache_dir requires a directory");

             write(conf, "");
             fs::create_directory_symlink(local, f.project / "link");
             contains(f.cli({"--cache-dir=link/", "cache", "stats"}, 2).err,
                      "cache directory must be a real directory");
             write(f.project / "existing/profiles/keep", "keep");
             contains(f.cli({"--cache-dir=existing", "cache", "clean"}, 2).err,
                      "configured cache directory must be empty");
             require(fs::exists(f.project / "existing/profiles/keep"),
                     "clean reached an unrelated directory");
         }},
        {"layer_precedence_at_run_time",
         [](Fixture &f) {
             auto p = f.script("p.cpp", "int main(){return VALUE;}\n");
             write(f.global, "cxxflags = [\"-DVALUE=1\"]\n");
             require(f.value(p) == 1, "global");
             write(f.project / ".cxx.conf",
                   "cxxflags = [\"-UVALUE\", \"-DVALUE=2\"]\n");
             require(f.value(p) == 2, "the directory's .cxx.conf");
             write(p.string() + ".cxx.conf",
                   "cxxflags = [\"-UVALUE\", \"-DVALUE=3\"]\n");
             require(f.value(p) == 3, "the script's configuration");
             Env e{{"CXXFLAGS", "-UVALUE -DVALUE=4"}};
             require(f.value(p, {}, e) == 4, "the environment");
             require(f.value(p, {"--cxxflag=-UVALUE", "--cxxflag=-DVALUE=5"},
                             e) == 5,
                     "the command line");
             // Located by the script, not the working directory.
             require(f.value(p, {}, {}, f.root) == 3, "run from elsewhere");
         }},

        {"no_ancestor_or_recursive_search",
         [](Fixture &f) {
             auto nested = f.project / "sub" / "deeper";
             fs::create_directories(nested);
             auto p = nested / "p.cpp";
             write(p, "int main(){return VALUE;}\n");
             write(f.project / ".cxx.conf", "cxxflags = [\"-DVALUE=7\"]\n");
             write(f.project / "sub" / ".cxx.conf",
                   "cxxflags = [\"-DVALUE=8\"]\n");
             write(nested / "other" / ".cxx.conf",
                   "cxxflags = [\"-DVALUE=9\"]\n");
             // No .cxx.conf beside it: VALUE stays undefined.
             require(f.value(p) == 1, "an ancestor's .cxx.conf applied");
             auto dump = f.cli({"--dump-config"}, 0, {}, nested).out;
             excludes(dump, "VALUE");
             contains(dump, (nested / ".cxx.conf").string() + " (not present)");
         }},

        {"scripts_sharing_a_directory",
         [](Fixture &f) {
             auto a = f.script("a.cpp", "int main(){return VALUE;}\n");
             auto b = f.script("b.cpp", "int main(){return VALUE;}\n");
             f.cli({"--save-config", "--cxxflag=-DVALUE=10"});
             f.cli({"--save-config", "--script", "a.cpp", "--cxxflag=-UVALUE",
                    "--cxxflag=-DVALUE=11"});
             require(f.value(a) == 11, "a's own configuration");
             require(f.value(b) == 10, "b shares only .cxx.conf");
             require(!fs::exists(b.string() + ".cxx.conf"),
                     "b's configuration created");
             f.cli({"--save-config", "--script", "b.cpp", "--cxxflag=-UVALUE",
                    "--cxxflag=-DVALUE=12"});
             require(f.value(a) == 11 && f.value(b) == 12,
                     "independent script configurations");
             same(read(a.string() + ".cxx.conf"),
                  "cxxflags = [\"-UVALUE\", \"-DVALUE=11\"]\n",
                  "a's file after saving b's");
         }},

        {"save_creates_and_updates_only_what_is_requested",
         [](Fixture &f) {
             auto conf = f.project / ".cxx.conf";
             auto r =
                 f.cli({"--save-config", "--cxxflag=-Wall", "--modules=off"});
             contains(r.out, "created " + conf.string());
             same(read(conf), "modules = false\ncxxflags = [\"-Wall\"]\n",
                  "created");

             write(conf, "# shared by the tools in this folder\n"
                         "cxxflags = [\"-O1\"]   # keep me\n"
                         "\n"
                         "  pch = false\n"
                         "packages = ['zlib']\n");
             r = f.cli({"--save-config", "--cxxflag=-Wextra", "--jobs=4",
                        "--no-pch"});
             contains(r.out, "updated");
             same(read(conf),
                  "# shared by the tools in this folder\n"
                  "cxxflags = [\"-Wextra\"]   # keep me\n"
                  "\n"
                  "  pch = false\n"
                  "packages = ['zlib']\n"
                  "jobs = 4\n",
                  "updated in place");
             // Repeating a save changes nothing: lists are replaced, not
             // appended.
             contains(f.cli({"--save-config", "--cxxflag=-Wextra"}).out,
                      "unchanged");
             // The former name of cache is replaced where it was written.
             write(conf, "validate_external_dependencies = true # old\n"
                         "pch = false\n");
             f.cli({"--save-config", "--cache=exists"});
             same(read(conf), "cache = \"exists\" # old\npch = false\n",
                  "legacy cache key");
             // No defaults, inherited values or environment are written.
             write(f.global, "cxxflags = [\"-g\"]\nstandard = \"c++20\"\n");
             fs::remove(conf);
             f.cli(
                 {"--save-config", "--ldflag=-pthread"}, 0,
                 {{"CXXFLAGS", "-O3"}, {"CXX", "clang++"}, {"LDFLAGS", "-s"}});
             same(read(conf), "ldflags = [\"-pthread\"]\n",
                  "only the requested setting");
             // Nothing given: an error, nothing created.
             fs::remove(conf);
             contains(f.cli({"--save-config"}, 2).err, "no setting given");
             require(!fs::exists(conf), "empty save created a file");
         }},

        {"save_records_policies_and_choices",
         [](Fixture &f) {
             f.cli({"--save-config", "--modules=auto", "--auto-link",
                    "--no-dependency-tracking", "--compile-commands",
                    "--artifacts=workspace", "--package=zlib",
                    "--no-default-module-paths"},
                   2);
             // auto_link = true needs tracking: refused, nothing written.
             require(!fs::exists(f.project / ".cxx.conf"),
                     "invalid combination written");
             f.cli({"--save-config", "--modules=auto", "--auto-link",
                    "--dependency-tracking", "--compile-commands",
                    "--artifacts=workspace", "--package=zlib",
                    "--no-default-module-paths", "--cache=strict",
                    "--jobs=auto"});
             same(read(f.project / ".cxx.conf"),
                  "cache = \"strict\"\njobs = auto\n"
                  "artifacts = \"workspace\"\ncompile_commands = true\n"
                  "dependency_tracking = true\nmodules = auto\n"
                  "auto_link = true\ndefault_module_paths = false\n"
                  "packages = [\"zlib\"]\n",
                  "policies");
         }},

        {"transient_and_unrepresentable_options",
         [](Fixture &f) {
             f.script("a.cpp");
             auto conf = f.project / ".cxx.conf";
             auto r = f.cli({"--save-config", "--rebuild", "--timings",
                             "--metrics", "--verbose", "--time-trace",
                             "--rebuild-pch", "--cxxflag=-Wall"});
             contains(r.err, "--rebuild applies to one run");
             contains(r.err, "--metrics applies to one run");
             // --rebuild-pch's implied pch = true is not recorded either.
             same(read(conf), "cxxflags = [\"-Wall\"]\n", "transient");

             write(conf, "pch = false\n");
             contains(
                 f.cli({"--save-config", "--cxxflag=-DA", "--cppflag=-UA"}, 2)
                     .err,
                 "cannot be recorded");
             contains(f.cli({"--save-config", "--static"}, 2).err,
                      "--static has no configuration key");
             contains(f.cli({"--save-config", "a.cpp", "x"}, 2).err,
                      "--script FILE");
             contains(f.cli({"--save-config=global", "--workspace=w"}, 2).err,
                      "global");
             contains(f.cli({"--save-config", "--source=b.cpp"}, 2).err,
                      "script's configuration");
             contains(f.cli({"--save-config=effective", "--cxxflag=-g"}, 2).err,
                      "local, global or script");
             contains(f.cli({"--dump-config=script"}, 2).err, "--script");
             contains(f.cli({"--save-config", "--dump-config"}, 2).err,
                      "exclusive");
             same(read(conf), "pch = false\n", "refused saves wrote");
             // Ordered cppflags then cxxflags are representable.
             f.cli({"--save-config", "--cppflag=-UA", "--cxxflag=-DA"});
             same(read(conf),
                  "pch = false\ncppflags = [\"-UA\"]\ncxxflags = [\"-DA\"]\n",
                  "ordered flags");
         }},

        {"relative_paths",
         [](Fixture &f) {
             auto p = f.script("p.cpp", "int main(){return VALUE;}\n");
             write(f.project / "inc" / "prefix.hpp", "#define VALUE 21\n");
             fs::create_directories(f.root / "elsewhere");
             // Given relative to the working directory, written relative to
             // the configuration's directory (beneath it) or absolute.
             f.cli({"--save-config", "--script", "project/p.cpp", "--pch",
                    "project/inc/prefix.hpp", "--module-path=project/mods",
                    "--module-path=elsewhere", "--workspace=project/ws"},
                   0, {}, f.root);
             same(read(p.string() + ".cxx.conf"),
                  "pch = true\npch_header = \"inc/prefix.hpp\"\n"
                  "workspace = \"ws\"\nmodule_paths = [\"mods\", \"" +
                      (f.root / "elsewhere").string() + "\"]\n",
                  "relative paths");
             // The layer dump keeps them as written (valid where it is);
             // the effective one is absolute.
             auto layer =
                 f.cli({"--dump-config=script", "--script", "p.cpp"}).out;
             contains(layer, "pch_header = \"inc/prefix.hpp\"");
             auto effective =
                 f.cli({"--dump-config=effective", "--script", "p.cpp"}).out;
             contains(effective, "pch_header = \"" +
                                     (f.project / "inc/prefix.hpp").string() +
                                     "\"");
             contains(effective,
                      "workspace = \"" + (f.project / "ws").string() + "\"");
             // The global configuration records absolute paths.
             f.cli({"--save-config=global", "--pch", "inc/prefix.hpp"});
             contains(read(f.global),
                      "pch_header = \"" +
                          (f.project / "inc/prefix.hpp").string() + "\"");
             // A run from another directory finds the header through the
             // configuration's directory.
             fs::remove(f.global);
             write(p.string() + ".cxx.conf",
                   "pch = true\npch_header = \"inc/prefix.hpp\"\n");
             require(f.value(p, {}, {}, f.root / "elsewhere") == 21,
                     "pch_header relative to the configuration");
         }},

        {"round_trip",
         [](Fixture &f) {
             auto p = f.script("p.cpp");
             write(f.global, "cxxflags = ['-g']\ncache_size_mb = 64\n"
                             "modules = \"on\"\npch = false\n");
             write(f.project / ".cxx.conf",
                   "# local\ncppflags = [\"-DQ=\\\"a b\\\"\", 'x\\y']\n"
                   "auto_link = off   # never\n"
                   "validate_external_dependencies = true\n"
                   "module_paths = [\"mods\"]\njobs = \"3\"\n");
             write(p.string() + ".cxx.conf",
                   "sources = [\"u.cpp\"]\nldlibs = [\"-lm\"]\n"
                   "artifacts = workspace\n");
             // Each layer: its dump, saved in its place, dumps the same.
             for (const auto &[layer, path] :
                  {std::pair{std::string("global"), f.global},
                   std::pair{std::string("local"), f.project / ".cxx.conf"},
                   std::pair{std::string("script"),
                             fs::path(p.string() + ".cxx.conf")}}) {
                 Args args{"--dump-config=" + layer, "--script", "p.cpp"};
                 auto before = f.cli(args).out;
                 auto effective =
                     f.cli({"--dump-config=effective", "--script", "p.cpp"})
                         .out;
                 write(path, before);
                 same(f.cli(args).out, before, layer + " round trip");
                 same(f.cli({"--dump-config=effective", "--script", "p.cpp"})
                          .out,
                      effective, layer + " effective after round trip");
             }
             auto local = read(f.project / ".cxx.conf");
             contains(local, "cache = \"strict\"");
             contains(local, "cppflags = [\"-DQ=\\\"a b\\\"\", \"x\\\\y\"]");
             contains(local, "auto_link = false");
             contains(local, "jobs = 3");

             // The effective dump is a valid script configuration that
             // means the same: alone, it reproduces itself.
             auto effective =
                 f.cli({"--dump-config=effective", "--script", "p.cpp"}).out;
             contains(effective, "# cache_size_mb = 64");
             auto q = f.script("q.cpp");
             write(q.string() + ".cxx.conf", effective);
             fs::remove(f.global);
             fs::remove(f.project / ".cxx.conf");
             same(values(f.cli({"--dump-config=effective", "--script", "q.cpp"})
                             .out),
                  values(effective), "effective dump reused");
         }},

        {"effective_policies_and_environment",
         [](Fixture &f) {
             auto out = f.cli({"--dump-config=effective"}).out;
             contains(out, "dependency_tracking = auto  # per build");
             contains(out, "modules = auto  # per build");
             contains(out, "auto_link = auto  # per build");
             contains(out, "# compiler: not set");

             out =
                 f.cli({"--dump-config=effective", "--no-dependency-tracking"})
                     .out;
             contains(out, "dependency_tracking = false");
             contains(out, "modules = false  # auto: off without dependency");
             contains(out, "auto_link = false  # auto: off without");

             out = f.cli({"--dump-config=effective", "--modules"}).out;
             contains(out, "dependency_tracking = auto  # on:");
             contains(out, "modules = true\n");

             // A combination runs would refuse is reported.
             contains(f.cli({"--dump-config=effective", "--modules",
                             "--pch-default"},
                            2)
                          .err,
                      "cannot be combined with a PCH");

             // The environment is shown, never written as values.
             Env e{{"CXX", "clang++ -stdlib=libc++"},
                   {"CXXFLAGS", "-O2 \"-DS=a b\""},
                   {"CXX_MODULE_PATH", "/m"}};
             out = f.cli({"--dump-config=effective"}, 0, e).out;
             contains(out, "#   CXX = \"clang++ -stdlib=libc++\"");
             contains(out, "#   CXXFLAGS = \"-O2 \\\"-DS=a b\\\"\"");
             contains(out, "#   CXX_MODULE_PATH = \"/m\"");
             contains(out, "compiler: not set (CXX selects it");
             contains(out, "cxxflags = []\n");
             contains(out, "module_paths = []\n");
             // Command-line flags and the environment cannot keep their
             // order in one file: said explicitly.
             auto r = f.cli({"--dump-config=effective", "--cxxflag=-g"}, 0, e);
             contains(r.err, "warning: the command line's compile flags");
             contains(r.out, "# warning:");
             contains(f.cli({"--dump-config=effective", "--static"}).err,
                      "--static has no configuration key");

             // Interleaved layers keep the compile order in cxxflags.
             write(f.global, "cxxflags = [\"-DA\"]\n");
             write(f.project / ".cxx.conf", "cppflags = [\"-UA\"]\n");
             out = f.cli({"--dump-config=effective"}).out;
             contains(out, "cppflags = []\ncxxflags = [\"-DA\", \"-UA\"]");
         }},

        {"edit_uses_visual_then_editor_and_validates",
         [](Fixture &f) {
             auto conf = f.project / ".cxx.conf";
             auto editor = f.root / "editor.sh";
             write(editor, "#!/bin/sh\necho \"$EDITOR_TAG\" >> \"" +
                               (f.root / "editors").string() +
                               "\"\nprintf '%s' \"$NEW_TEXT\" > \"$1\"\n");
             fs::permissions(editor, fs::perms::owner_all);
             Env visual{{"VISUAL", "/bin/sh " + editor.string()},
                        {"EDITOR", "false"},
                        {"EDITOR_TAG", "visual"},
                        {"NEW_TEXT", "cxxflags = [\"-Wall\"] # edited\n"}};
             contains(f.cli({"--edit-config"}, 0, visual).out,
                      "created " + conf.string());
             same(read(conf), "cxxflags = [\"-Wall\"] # edited\n", "edited");
             Env editor_only{{"EDITOR", editor.string()},
                             {"EDITOR_TAG", "editor"},
                             {"NEW_TEXT", "pch = false\n"}};
             f.cli({"--edit-config"}, 0, editor_only);
             same(read(f.root / "editors"), "visual\neditor\n",
                  "VISUAL first, then EDITOR");

             // Invalid text, a failing editor or a conflict with the
             // layers below: the file is kept as it was.
             Env bad{{"EDITOR", editor.string()},
                     {"NEW_TEXT", "pch = maybe\n"}};
             auto r = f.cli({"--edit-config"}, 2, bad);
             contains(r.err, conf.string() + ":1: pch must be true or false");
             contains(r.err, "edited copy is kept at");
             same(read(conf), "pch = false\n", "invalid edit published");
             f.cli({"--edit-config"}, 2, {{"EDITOR", "false"}});
             same(read(conf), "pch = false\n", "failed editor published");
             write(f.global, "pch = true\n");
             f.cli({"--edit-config"}, 2,
                   {{"EDITOR", editor.string()},
                    {"NEW_TEXT", "modules = true\n"}});
             same(read(conf), "pch = false\n", "conflicting edit published");

             // A broken file can be repaired (save refuses to touch it).
             write(conf, "cxxflags = [\n");
             contains(f.cli({"--save-config", "--cxxflag=-g"}, 2).err,
                      "--edit-config");
             f.cli({"--edit-config"}, 0,
                   {{"EDITOR", editor.string()},
                    {"NEW_TEXT", "cxxflags = []\n"}});
             same(read(conf), "cxxflags = []\n", "repaired");

             // Settings on the command line seed the edited copy.
             auto seen = f.root / "seen";
             write(editor, "#!/bin/sh\ncp \"$1\" \"" + seen.string() + "\"\n");
             f.cli({"--edit-config", "--ldflag=-pthread"}, 0,
                   {{"EDITOR", editor.string()}});
             same(read(seen), "cxxflags = []\nldflags = [\"-pthread\"]\n",
                  "seeded copy");
             same(read(conf), read(seen), "seeded save");
             // An untouched template creates nothing.
             fs::remove(f.global);
             f.script("a.cpp");
             contains(f.cli({"--edit-config", "--script", "a.cpp"}, 0,
                            {{"EDITOR", "true"}})
                          .out,
                      "unchanged");
             require(!fs::exists(f.project / "a.cpp.cxx.conf"),
                     "template saved");
         }},

        {"atomic_publication_keeps_permissions_and_symlinks",
         [](Fixture &f) {
             auto real = f.root / "dotfiles" / "shared.conf";
             write(real, "# mine\npch = false\n");
             fs::permissions(real, fs::perms::owner_read |
                                       fs::perms::owner_write |
                                       fs::perms::group_read);
             auto conf = f.project / ".cxx.conf";
             fs::create_symlink(real, conf);
             f.cli({"--save-config", "--cxxflag=-g"});
             require(fs::is_symlink(conf), "symlink replaced");
             same(read(real), "# mine\npch = false\ncxxflags = [\"-g\"]\n",
                  "through the symlink");
             require((fs::status(real).permissions() & fs::perms::all) ==
                         (fs::perms::owner_read | fs::perms::owner_write |
                          fs::perms::group_read),
                     "permissions changed");
             for (const auto &e : fs::directory_iterator(real.parent_path())) {
                 require(e.path() == real,
                         "temporary file left: " + e.path().string());
             }
             if (::geteuid() != 0) {
                 // An unwritable directory: an error, the file untouched.
                 auto locked = f.root / "locked";
                 fs::create_directories(locked);
                 write(locked / ".cxx.conf", "pch = false\n");
                 fs::permissions(locked,
                                 fs::perms::owner_read | fs::perms::owner_exec);
                 f.cli({"--save-config", "--cxxflag=-g"}, 2, {}, locked);
                 fs::permissions(locked, fs::perms::owner_all);
                 same(read(locked / ".cxx.conf"), "pch = false\n",
                      "failed save changed the file");
             }
         }},

        {"dump_scope_defaults",
         [](Fixture &f) {
             f.script("p.cpp");
             write(f.project / ".cxx.conf", "jobs = 2\n");
             auto local = f.cli({"--dump-config"}).out;
             contains(local, "# cxx_execute: local configuration, " +
                                 (f.project / ".cxx.conf").string());
             same(values(local), "jobs = 2\n", "local by default");
             auto script = f.cli({"--dump-config", "--script", "p.cpp"}).out;
             contains(script, "script configuration");
             contains(script, "(not present)");
             auto effective = f.cli({"--dump-config=effective"}).out;
             contains(effective, "# For inspection");
             contains(effective, "jobs = 2\n");
         }},

        {"unset_and_clear",
         [](Fixture &f) {
             auto p = f.script("p.cpp", "int main(){return VALUE;}\n");
             auto conf = fs::path(p.string() + ".cxx.conf");
             write(f.project / ".cxx.conf", "cxxflags = [\"-DVALUE=2\"]\n");
             write(conf, "# mine\ncxxflags = [\"-UVALUE\", \"-DVALUE=3\"]\n"
                         "jobs = 2 # two\nvalidate_external_dependencies = "
                         "true\n");
             require(f.value(p) == 3, "script override");
             // Unset: the override goes, the inherited value returns; the
             // rest of the file stays. --unset-config alone saves.
             auto r = f.cli({"--unset-config=cxxflags", "--script", "p.cpp"});
             contains(r.out, "cxxflags (unset)");
             same(read(conf),
                  "# mine\njobs = 2 # two\nvalidate_external_dependencies = "
                  "true\n",
                  "unset");
             require(f.value(p) == 2, "inherited after unset");
             // cache also removes its former name.
             f.cli({"--save-config", "--script", "p.cpp",
                    "--unset-config=cache"});
             same(read(conf), "# mine\njobs = 2 # two\n", "unset cache");
             contains(
                 f.cli({"--unset-config=sources", "--script", "p.cpp"}).out,
                 "unchanged");
             // A preview does not write.
             auto preview = f.cli({"--dump-config", "--script", "p.cpp",
                                   "--unset-config=jobs"})
                                .out;
             same(values(preview), "", "unset preview");
             same(read(conf), "# mine\njobs = 2 # two\n", "preview wrote");

             // Clear: the layer's own list, written empty; inherited
             // entries still apply (lists accumulate).
             f.cli({"--clear-config=cxxflags", "--clear-config=packages",
                    "--script", "p.cpp"});
             same(read(conf),
                  "# mine\njobs = 2 # two\ncxxflags = []\npackages = []\n",
                  "cleared");
             require(f.value(p) == 2, "a cleared list removes no inherited "
                                      "entry");
             auto dump = f.cli({"--dump-config", "--script", "p.cpp"}).out;
             contains(dump, "packages = []\ncxxflags = []\n");
             write(conf, dump);
             same(f.cli({"--dump-config", "--script", "p.cpp"}).out, dump,
                  "empty lists round trip");

             // Removing every key removes the file; comments keep it.
             write(conf, "jobs = 2\n");
             contains(f.cli({"--unset-config=jobs", "--script", "p.cpp"}).out,
                      "removed " + conf.string());
             require(!fs::exists(conf), "empty layer kept");

             // Refusals.
             contains(f.cli({"--unset-config=bogus"}, 2).err,
                      "unknown configuration key: bogus");
             contains(f.cli({"--clear-config=jobs"}, 2).err,
                      "applies to lists");
             contains(f.cli({"--unset-config=cxxflags", "--cxxflag=-g"}, 2).err,
                      "both unset and set");
             contains(f.cli({"--clear-config=ldlibs", "--lib=-lm"}, 2).err,
                      "both cleared and set");
             contains(
                 f.cli({"--dump-config=effective", "--unset-config=jobs"}, 2)
                     .err,
                 "not the effective configuration");
             contains(f.cli({"--unset-config"}, 2).err, "missing value");
         }},

        {"every_key_has_an_option_and_round_trips",
         [](Fixture &f) {
             auto p = f.script("p.cpp");
             fs::create_directories(f.project / "mods");
             Args all{"--save-config",
                      "--script",
                      "p.cpp",
                      "--compiler=g++",
                      "--standard=c++20",
                      "--optimization=2",
                      "--pch-default",
                      "--cache=strict",
                      "--jobs=3",
                      "--workspace=ws",
                      "--artifacts=workspace",
                      "--compile-commands",
                      "--dependency-tracking=auto",
                      "--modules=off",
                      "--auto-link=off",
                      "--default-module-paths",
                      "--module-path=mods",
                      "--package=zlib",
                      "--source=u.cpp",
                      "--cppflag=-DA",
                      "--cxxflag=-Wall",
                      "--ldflag=-L/opt/lib",
                      "--lib=-lm"};
             f.cli(all);
             const std::string expected =
                 "compiler = \"g++\"\nstandard = \"c++20\"\n"
                 "optimization = \"2\"\npch = true\npch_header = \"\"\n"
                 "cache = \"strict\"\njobs = 3\nworkspace = \"ws\"\n"
                 "artifacts = \"workspace\"\ncompile_commands = true\n"
                 "dependency_tracking = auto\nmodules = false\n"
                 "auto_link = false\ndefault_module_paths = true\n"
                 "module_paths = [\"mods\"]\npackages = [\"zlib\"]\n"
                 "sources = [\"u.cpp\"]\ncppflags = [\"-DA\"]\n"
                 "cxxflags = [\"-Wall\"]\nldflags = [\"-L/opt/lib\"]\n"
                 "ldlibs = [\"-lm\"]\n";
             auto conf = fs::path(p.string() + ".cxx.conf");
             same(read(conf), expected, "every key");
             auto dump = f.cli({"--dump-config", "--script", "p.cpp"}).out;
             same(values(dump), expected, "dump of every key");
             write(conf, dump);
             same(f.cli({"--dump-config", "--script", "p.cpp"}).out, dump,
                  "round trip of every key");
             // Saving the same again changes nothing.
             contains(f.cli(all).out, "unchanged");

             // cache_size_mb: global only, as on the command line.
             contains(f.cli({"--save-config", "--cache-size-mb=64"}, 2).err,
                      "global");
             f.cli({"--save-config=global", "--cache-size-mb=64",
                    "--no-default-module-paths"});
             same(read(f.global),
                  "cache_size_mb = 64\ndefault_module_paths = false\n",
                  "global keys");
             auto effective =
                 f.cli({"--dump-config=effective", "--script", "p.cpp"}).out;
             contains(effective, "# cache_size_mb = 64");
             // The script's true overrides the global false.
             contains(effective, "default_module_paths = true\n");
             contains(
                 f.cli({"--dump-config=effective", "--cache-size-mb=1x"}, 2)
                     .err,
                 "invalid cache_size_mb");
         }},

        {"standard_and_optimization_options_apply",
         [](Fixture &f) {
             auto p = f.script("p.cpp",
                               "int main(){\n#ifdef __OPTIMIZE__\nreturn 2;\n"
                               "#else\nreturn __cplusplus == 202002L ? 20 : "
                               "23;\n#endif\n}\n");
             require(f.value(p) == 23, "default standard");
             require(f.value(p, {"--standard=c++20"}) == 20, "--standard");
             require(f.value(p, {"--optimization=2"}) == 2, "--optimization");
             f.cli({"--save-config", "--standard=c++20"});
             require(f.value(p) == 20, "saved standard");
             // The command line still overrides the layer.
             require(f.value(p, {"--standard=c++23"}) == 23, "CLI over layer");
             contains(f.cli({"--dump-config=effective", "--standard="}, 2).err,
                      "cannot be empty");
         }},

        {"pch_default_is_explicit",
         [](Fixture &f) {
             auto p = f.script("p.cpp");
             auto conf = fs::path(p.string() + ".cxx.conf");
             f.cli({"--save-config", "--script", "p.cpp", "--pch-default"});
             // Written even though no layer below names a header now ...
             same(read(conf), "pch = true\npch_header = \"\"\n",
                  "explicit built-in header");
             // ... so a header named below later does not replace it.
             write(f.project / "prefix.hpp", "#pragma once\n");
             f.cli({"--save-config", "--pch", "prefix.hpp"});
             auto effective =
                 f.cli({"--dump-config=effective", "--script", "p.cpp"}).out;
             contains(effective,
                      "pch_header = \"\"  # the built-in prefix header");
         }},

        {"module_paths_precedence",
         [](Fixture &f) {
             auto p = f.script("p.cpp");
             write(f.global,
                   "module_paths = [\"" + (f.root / "g").string() + "\"]\n");
             write(f.project / ".cxx.conf", "module_paths = [\"l\"]\n");
             write(p.string() + ".cxx.conf", "module_paths = [\"s\"]\n");
             auto order = [](const std::string &text, const Args &dirs) {
                 std::size_t at = 0;
                 for (const auto &d : dirs) {
                     auto next = text.find("\"" + d + "\"", at);
                     require(next != std::string::npos,
                             "missing " + d + " after offset " +
                                 std::to_string(at) + " in:\n" + text);
                     at = next;
                 }
             };
             const auto c = (f.root / "c").string(),
                        e = (f.root / "e").string(),
                        s = (f.project / "s").string(),
                        l = (f.project / "l").string(),
                        g = (f.root / "g").string();
             Env env{{"CXX_MODULE_PATH", e}};
             // What the module search uses, by origin.
             auto r =
                 f.cli({"modules", "paths", "--format=json", "--compiler",
                        compiler, "--script", "p.cpp", "--module-path=" + c},
                       0, env);
             order(r.out, {c, e, s, l, g});
             contains(r.out, "\"origin\":\"directory-config\"");
             // The effective dump lists the configured ones in that order.
             auto effective = f.cli({"--dump-config=effective", "--script",
                                     "p.cpp", "--module-path=" + c})
                                  .out;
             order(effective, {c, s, l, g});
             // Without --script, module diagnostics read ./.cxx.conf.
             r = f.cli(
                 {"modules", "paths", "--format=json", "--compiler", compiler});
             order(r.out, {f.project.string(), l, g});
             excludes(r.out, "\"" + s + "\"");
         }},

        {"cached_executables_follow_layer_changes",
         [](Fixture &f) {
             auto p = f.script("p.cpp", "int main(){return VALUE;}\n");
             auto conf = f.project / ".cxx.conf";
             write(f.global, "cxxflags = [\"-DVALUE=1\"]\n");
             auto status = [&](Args flags, int expected,
                               const std::string &cache) {
                 Args cmd{exe, "--compiler", compiler, "--verbose"};
                 cmd.insert(cmd.end(), flags.begin(), flags.end());
                 cmd.push_back(p.string());
                 auto r = run(cmd, f.env, f.project);
                 require(r.code == expected,
                         "expected " + std::to_string(expected) + ", got " +
                             std::to_string(r.code) + "\n" + r.err);
                 contains(r.err, cache);
                 return r;
             };
             status({}, 1, "Binary cache: MISS");
             status({}, 1, "Binary cache: HIT");
             // Creation: a new key, never the stored binary.
             f.cli(
                 {"--save-config", "--cxxflag=-UVALUE", "--cxxflag=-DVALUE=2"});
             status({}, 2, "Binary cache: MISS");
             // The fast path holds with the layer: no subprocess on a hit.
             auto hit = status({"--metrics"}, 2, "Binary cache: HIT");
             contains(hit.err, "Metric subprocesses: 0,");
             // Edition.
             auto editor = f.root / "editor.sh";
             write(editor, "#!/bin/sh\nprintf 'cxxflags = [\"-UVALUE\", "
                           "\"-DVALUE=3\"]\\n' > \"$1\"\n");
             fs::permissions(editor, fs::perms::owner_all);
             f.cli({"--edit-config"}, 0, {{"EDITOR", editor.string()}});
             status({}, 3, "Binary cache: MISS");
             // exists runs the last build for these options only.
             status({"--cache=exists"}, 3, "source not checked");
             // Removal: back to the binary of the global settings.
             f.cli({"--unset-config=cxxflags"});
             require(!fs::exists(conf), "layer kept");
             status({}, 1, "Binary cache: HIT");
             status({"--cache=exists"}, 1, "");
             write(conf, "cxxflags = [\"-UVALUE\", \"-DVALUE=4\"]\n");
             status({"--cache=exists"}, 4, "Binary cache: MISS");
             fs::remove(conf);
             status({"--cache=exists"}, 1, "");
         }},

        {"concurrent_saves_lose_nothing",
         [](Fixture &f) {
             const std::vector<Args> saves{{"--standard=c++20"},
                                           {"--optimization=1"},
                                           {"--jobs=3"},
                                           {"--cache=strict"},
                                           {"--compiler=g++"},
                                           {"--cppflag=-DA"},
                                           {"--cxxflag=-DB"},
                                           {"--ldflag=-L/x"},
                                           {"--lib=-lm"},
                                           {"--package=zlib"},
                                           {"--artifacts=workspace"},
                                           {"--compile-commands"}};
             auto conf = f.project / ".cxx.conf";
             for (int round = 0; round < 3; ++round) {
                 fs::remove(conf);
                 std::vector<std::future<Result>> runs;
                 for (const auto &s : saves) {
                     Args args{"--save-config"};
                     args.insert(args.end(), s.begin(), s.end());
                     auto cache = f.root / ("writer-cache-" +
                                            std::to_string(runs.size()));
                     runs.push_back(
                         std::async(std::launch::async, [&f, args, cache] {
                             return f.cli(args, 0,
                                          {{"XDG_CACHE_HOME", cache.string()}});
                         }));
                 }
                 for (auto &r : runs) {
                     r.get();
                 }
                 auto text = read(conf);
                 for (const auto *key :
                      {"standard", "optimization", "jobs", "cache", "compiler",
                       "cppflags", "cxxflags", "ldflags", "ldlibs", "packages",
                       "artifacts", "compile_commands"}) {
                     contains(text, std::string(key) + " = ");
                 }
             }
             // An edit does not overwrite a save made while it was open.
             auto editor = f.root / "editor.sh";
             write(editor, "#!/bin/sh\n\"" + exe +
                               "\" --save-config --jobs=7 >/dev/null || exit "
                               "9\nprintf 'jobs = 1\\n' > \"$1\"\n");
             fs::permissions(editor, fs::perms::owner_all);
             auto r =
                 f.cli({"--edit-config"}, 2, {{"EDITOR", editor.string()}});
             contains(r.err, "changed while it was being edited");
             contains(read(conf), "jobs = 7\n");
         }},

        {"administrative_operations_run_no_tools", [](Fixture &f) {
             // Every tool a build could run records itself; PATH has only
             // them.
             auto bin = f.root / "bin";
             auto marker = f.root / "ran";
             for (const auto *tool :
                  {"c++", "g++", "clang++", "pkg-config", "pkgconf",
                   "clang-scan-deps", "cc", "ld", "dpkg-query"}) {
                 write(bin / tool, "#!/bin/sh\necho " + std::string(tool) +
                                       " >> " + marker.string() + "\n");
                 fs::permissions(bin / tool, fs::perms::owner_all);
             }
             auto editor = f.root / "editor.sh";
             write(editor, "#!/bin/sh\nprintf 'jobs = 2\\n' > \"$1\"\n");
             fs::permissions(editor, fs::perms::owner_all);
             Env e{{"PATH", bin.string()},
                   {"CXX", (bin / "clang++").string()},
                   {"EDITOR", editor.string()}};
             auto p = f.script("p.cpp", "import std;\n#include <zlib.h>\n"
                                        "int main(){}\n");
             write(f.project / ".cxx.conf", "packages = [\"zlib\"]\n");
             Args common{"--script",       p.string(),
                         "--compiler",     (bin / "g++").string(),
                         "--package=zlib", "--modules",
                         "--auto-link"};
             for (const auto *op :
                  {"--dump-config", "--dump-config=effective",
                   "--dump-config=local", "--dump-config=global",
                   "--dump-config=script", "--save-config",
                   "--save-config=local", "--edit-config=global",
                   "--unset-config=jobs", "--clear-config=ldlibs"}) {
                 Args args{op};
                 args.insert(args.end(), common.begin(), common.end());
                 f.cli(args, 0, e);
             }
             require(!fs::exists(marker),
                     "a tool ran: " +
                         (fs::exists(marker) ? read(marker) : std::string()));
         }}};

    int failures = 0;
    const std::string filter = argc == 3 ? argv[2] : "";
    std::erase_if(tests, [&](const auto &t) {
        return t.first.find(filter) == std::string::npos;
    });
    for (auto &[name, test] : tests) {
        std::cout << name << " ... " << std::flush;
        try {
            Fixture f;
            test(f);
            std::cout << "PASS\n";
        } catch (const std::exception &e) {
            ++failures;
            std::cout << "FAIL: " << e.what() << '\n';
        }
    }
    std::cout << tests.size() << " cases, " << failures << " failures\n";
    return (failures != 0) ? 1 : 0;
}
