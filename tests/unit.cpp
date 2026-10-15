#include "cxx_execute.hpp"
#include <iostream>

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
        require(hash("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca4"
                            "95991b7852b855",
                "SHA256 empty");
        require(hash("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9"
                               "cb410ff61f20015ad",
                "SHA256 abc");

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

        Manifest manifest;
        manifest.extra = fields;
        manifest.files.push_back({"file", "stat", "link", "digest"});
        manifest.dirs.emplace_back("dir", "stat");
        require(Manifest::parse(manifest.serialize()).serialize() ==
                    manifest.serialize(),
                "manifest round trip");

        require(volatile_source("__TI\\\nME__", false),
                "spliced volatile macro");

        require(volatile_source("__has_include(\"optional\")", false),
                "negative include query");
        require(!volatile_source("int main() {}", false),
                "ordinary source cacheable");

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

        write_file(root / "first/sub/header.hpp", "same contents");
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

        manifest.files.push_back(manifest.files.front());
        require(Manifest::parse(manifest.serialize()).files.size() == 1,
                "identical manifest records deduplicated");

        std::cout << "unit tests passed\n";
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
