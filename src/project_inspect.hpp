#pragma once
// What a module facade needs to know about an existing C/C++ library,
// gathered from its installed metadata. Nothing is configured or built
// here: pkg-config reads .pc files, installed trees are listed, existing
// compile_commands.json and CMake File API replies are read. Evaluating a
// CMake package configuration (a throwaway consumer project) and building
// a source tree are separate, explicit operations.
#include "cxx_execute.hpp"

namespace cxx::inspect {

struct ModuleInterface {
    std::string name;   // logical module name
    std::string source; // interface unit, absolute
    std::string origin; // where it was announced
};

struct Project {
    std::string name, version;
    // How the package was found: pkg-config, prefix, headers, source-tree.
    std::string origin;
    std::string pkg_config;   // pkg-config package name, when there is one
    Strings pc_files;         // .pc files read (the package's and Requires)
    Strings pkg_config_path;  // directories added to PKG_CONFIG_PATH
    // Whether pkg-config finds the package without those directories (a
    // consumer's .pc can then Require it).
    bool default_search = true;
    Strings include_dirs;     // the consumer's include directories
    Strings headers;          // public headers, absolute, sorted
    Strings umbrella;         // include spellings of likely umbrella headers
    Strings cflags, libs;     // consumer flags, metadata order
    Strings definitions;      // -D/-U among cflags (API and ABI relevant)
    Strings requires_;        // Requires closure (pkg-config names)
    Strings libraries;        // library files found (absolute)
    std::string library_type; // shared, static, both, header-only, unknown
    std::string library_dir;
    bool library_dir_is_default = true; // searched by the linker anyway
    Strings cmake_configs;    // <Name>Config.cmake / <name>-config.cmake
    Strings compile_commands; // compile_commands.json found
    Strings file_api_replies; // CMake File API reply indexes found
    std::vector<ModuleInterface> modules; // announced interfaces
    Strings notes;            // what was not determined and why

    std::string json() const;
};

struct Request {
    fs::path path;         // prefix, include dir, header, .pc or source tree
    std::string package;   // pkg-config name (with or without path)
    Strings pkg_config_path; // extra PKG_CONFIG_PATH entries
};

// Throws Error (exit code 2) when nothing usable is found.
Project inspect(const Request &request);

// Explicit evaluation of a CMake package configuration: a throwaway
// consumer project runs find_package(<package> CONFIG) and records the
// imported targets' INTERFACE_* properties, which are what a consumer
// target receives (the library's private flags never appear there).
struct CMakeRequest {
    std::string package;   // find_package name (case-sensitive)
    std::string target;    // imported target; empty: the only candidate
    Strings prefix_path;   // CMAKE_PREFIX_PATH
    std::string compiler;  // CMAKE_CXX_COMPILER
    fs::path scratch;      // private temporary directory
};
Project inspect_cmake_package(const CMakeRequest &request);

// The pkg-config executable (PKG_CONFIG, pkg-config, pkgconf); empty if
// none is installed.
std::string pkg_config_executable();

// Runs pkg-config with PKG_CONFIG_PATH extended by `path` (prepended).
Result pkg_config(const Strings &args, const Strings &path = {},
                  const Strings &environment = {});

// A header's spelling relative to the include directory containing it,
// e.g. "<xlnt/xlnt.hpp>"; empty when none contains it.
std::string header_spelling(const fs::path &header, const Strings &include_dirs);
bool package_include_dir(const fs::path &dir, std::string_view package);

// Directories the linker searches without -L (from the compiler driver
// when given, otherwise the usual system directories).
bool default_library_dir(const fs::path &dir);

} // namespace cxx::inspect
