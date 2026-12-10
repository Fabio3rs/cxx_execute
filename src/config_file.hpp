#pragma once
// The configuration files and the command line that selects them: shared by
// the option parser (config.cpp) and the configuration operations
// (config_ops.cpp). Not part of the library interface.
#include "cxx_execute.hpp"
#include <optional>

namespace cxx::config {

// Configuration files, in loading order: each later one is applied on top.
//   Global     $XDG_CONFIG_HOME/cxx_execute/config.conf
//   Directory  .cxx.conf in the script's directory (shared by its scripts)
//   Script     script.cpp.cxx.conf
enum class Layer : std::uint8_t { Global, Directory, Script };
std::string_view layer_name(Layer layer);

// Explicit policy settings: unset ones keep the defaults.
struct Policies {
    std::optional<FeaturePolicy> tracking, modules, auto_link;
    std::optional<bool> compile_commands, workspace_artifacts;
};

fs::path global_path();
fs::path directory_path(const fs::path &directory);
fs::path script_path(const std::string &script);

// The launcher's parser: applies one document's settings to out, in place
// (flags append; relative paths resolve against path's directory). Errors
// name path and line.
void parse(std::string_view text, const fs::path &path, Layer layer,
           Options &out, Policies &policies);
// The same from a file; a missing file sets nothing. True if it exists.
bool load(const fs::path &path, Layer layer, Options &out, Policies &policies);

// Lexical pieces of the format.
std::string quote(std::string_view text);
// The length of the value that starts text (a quoted string, an array or a
// bare word); what follows it is spacing and an optional comment.
std::size_t value_extent(std::string_view text);
std::string scalar(std::string_view text);
Strings array(std::string_view text);
bool boolean(const std::string &key, std::string value);
std::string word(std::string value);
unsigned parse_jobs(std::string_view value);
// cache_size_mb: MiB, at most 1 PiB.
std::uint64_t parse_cache_size(std::string_view value);
std::string_view policy_name(FeaturePolicy policy);

// The command line as given, before any configuration file is read.
struct CommandLine {
    Options cli; // action, script, transient options, absolute paths
    Flags flags; // --cppflag/--cxxflag (ordered), --ldflag, --lib
    std::optional<bool> pch;
    bool default_pch = false; // --pch-default (the built-in header)
    std::optional<unsigned> jobs;
    std::optional<CacheMode> cache;
    Policies policies;
    Strings sources, packages, module_paths; // absolute
    std::optional<std::string> standard, optimization;
    std::optional<std::uint64_t> cache_size_mb;
    std::optional<bool> default_module_paths;
    std::string for_script; // --script FILE (absolute)
    // --dump-config / --save-config / --edit-config and its =LAYER.
    std::string config_action, config_layer;
    // --unset-config=KEY (remove from the layer, inheriting again) and
    // --clear-config=KEY (the layer's own list, written empty).
    Strings unset, clear;
    Strings transient;   // options that apply to one run only
    Strings without_key; // build options no configuration key records
};
CommandLine parse_command_line(int argc, char **argv);

// What the layers are for a command line: the script's directory, otherwise
// (configuration operations without a script) the working directory.
struct Layers {
    fs::path global, directory, script; // script: empty without a script
};
Layers layers_for(const CommandLine &cl);

// Configuration files, then the environment (when requested), then the
// command line. Policies as set (before defaults) through *policies.
Options resolve(const CommandLine &cl, bool environment,
                Policies *policies = nullptr);
// Defaults and consistency checks of the policies (throws Error).
void finalize(Options &out, const Policies &policies);

} // namespace cxx::config

namespace cxx {
// --dump-config, --save-config, --edit-config.
int config_command(int argc, char **argv);
} // namespace cxx
