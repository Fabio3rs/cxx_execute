#include "cxx_execute.hpp"
#include "sha256.hpp"
#include <algorithm>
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
        require(file_hash(root / "first/sub/header.hpp") == hash("same contents"),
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

        manifest.files.push_back(manifest.files.front());
        require(Manifest::parse(manifest.serialize()).files.size() == 1,
                "identical manifest records deduplicated");

        std::cout << "unit tests passed\n";
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
