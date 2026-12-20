// cxx_execute modules paths | capabilities | find NAME... | list | refresh
#include "build.hpp"
#include "internal.hpp"
#include "json.hpp"
#include "modules.hpp"
#include <iostream>

namespace cxx {
namespace {
std::string_view capability_name(Capability c) {
    switch (c) {
    case Capability::Available:
        return "yes";
    case Capability::Unavailable:
        return "no";
    case Capability::Unknown:
        return "unknown";
    }
    return "unknown";
}

std::string json_list(const Strings &items) {
    std::string out = "[";
    for (std::size_t i = 0; i < items.size(); ++i) {
        out += (i != 0 ? "," : "") + json::quote(items[i]);
    }
    return out + "]";
}

std::string provider_json(const ModuleProvider &p) {
    Strings sources;
    for (const auto &s : p.sources) {
        sources.push_back(s.string());
    }
    return "{\"name\":" + json::quote(p.name) +
           ",\"origin\":" + json::quote(origin_name(p.origin)) +
           ",\"interface\":" + json::quote(p.interface.string()) +
           ",\"bmi\":" + json::quote(p.bmi.string()) +
           ",\"sources\":" + json_list(sources) +
           ",\"packages\":" + json_list(p.packages) +
           ",\"flags\":" + json_list(p.flags) +
           ",\"manifest\":" + json::quote(p.manifest.string()) +
           ",\"where\":" + json::quote(p.where) + "}";
}

void describe(std::ostream &out, const ModuleProvider &p,
              std::string_view indent) {
    out << indent << (p.interface.empty() ? p.bmi : p.interface).string()
        << "\n"
        << indent << "  from: " << p.where << "\n";
    for (const auto &s : p.sources) {
        out << indent << "  implementation: " << s.string() << "\n";
    }
    if (!p.packages.empty()) {
        out << indent << "  packages:";
        for (const auto &pkg : p.packages) {
            out << " " << pkg;
        }
        out << "\n";
    }
    if (!p.flags.empty()) {
        out << indent << "  interface flags:";
        for (const auto &f : p.flags) {
            out << " " << f;
        }
        out << "\n";
    }
}
} // namespace

int modules_command(const Options &o) {
    Log log;
    log.verbose = o.verbose;
    log.timings = o.timings;
    if (o.metrics) {
        metrics::enable();
    }
    const auto start = Clock::now();
    Cache cache(o.cache_dir);
    const auto policy = ExecutionPolicy::from_jobs(o.jobs);
    const auto &operation = o.inputs.front();
    const Strings arguments(o.inputs.begin() + 1, o.inputs.end());
    const bool json_format = o.format == "json";
    if (o.format != "text" && o.format != "json") {
        throw Error("modules: format must be text or json", 2);
    }
    auto toolchain = [&] {
        Options discovery = o;
        if (discovery.script.empty()) {
            discovery.script = (fs::current_path() / "modules.cpp").string();
        }
        return discover(discovery, cache, log, policy);
    };

    if (operation == "paths") {
        auto compiler = toolchain();
        ModuleResolver resolver(o, compiler, cache, log, policy);
        const bool clang = compiler.family == "clang";
        const bool forward =
            clang
                ? compiler.capabilities.prebuilt_module_paths ==
                      Capability::Available
                : compiler.capabilities.module_mapper == Capability::Available;
        if (json_format) {
            std::cout << "[";
            bool first = true;
            for (const auto &e : resolver.search_path()) {
                std::cout << (first ? "" : ",") << "{\"directory\":"
                          << json::quote(e.directory.string())
                          << ",\"origin\":" << json::quote(e.origin)
                          << ",\"exists\":" << (e.exists ? "true" : "false")
                          << "}";
                first = false;
            }
            std::cout << "]\n";
            return 0;
        }
        std::cout << "Module search path (in precedence order):\n";
        for (const auto &e : resolver.search_path()) {
            std::cout << "  " << e.directory.string() << "  [" << e.origin
                      << (e.exists ? "" : ", missing") << "]\n";
        }
        std::cout << "Then: pkg-config metadata (cxx_modules variables)";
        auto pkg_config = find_pkg_config();
        if (pkg_config.empty()) {
            std::cout << ": pkg-config not found\n";
        } else {
            auto r = process(
                ProcessSpec{{pkg_config, "--variable", "pc_path", "pkg-config"},
                            {},
                            false});
            std::cout << " along:\n";
            for (const auto &d : pkg_config_search_path(trim(r.output))) {
                std::cout << "  " << d << "\n";
            }
        }
        std::cout << "Then: module manifests in the compiler's library "
                     "directories:\n";
        for (const auto &d : compiler.library_roots) {
            std::cout << "  " << fs::path(d).lexically_normal().string()
                      << "\n";
        }
        std::cout << "Forwarded to the compiler for prebuilt interfaces "
                  << (forward ? (clang ? "(-fprebuilt-module-path, when a "
                                         "module has no interface source):"
                                       : "(module mapper lines, when a "
                                         "module has no interface source):")
                              : "(not supported by this compiler)")
                  << "\n";
        if (forward) {
            for (const auto &d : resolver.prebuilt_directories()) {
                std::cout << "  " << d << "\n";
            }
        }
        return 0;
    }

    if (operation == "capabilities") {
        auto compiler = toolchain();
        const auto &c = compiler.capabilities;
        std::vector<std::pair<std::string, Capability>> rows{
            {"named_modules", c.named_modules},
            {"explicit_module_mapping", c.explicit_module_mapping},
            {"prebuilt_module_paths", c.prebuilt_module_paths},
            {"module_mapper", c.module_mapper},
            {"modules_driver", c.modules_driver},
            {"reduced_bmi", c.reduced_bmi},
            {"standard_library_manifest", c.std_library_manifest},
        };
        if (json_format) {
            std::cout << "{\"compiler\":"
                      << json::quote(compiler.command.front())
                      << ",\"family\":" << json::quote(compiler.family);
            for (const auto &[name, value] : rows) {
                std::cout << "," << json::quote(name) << ":"
                          << json::quote(capability_name(value));
            }
            std::cout << ",\"standard_library_manifest_path\":"
                      << json::quote(compiler.std_module_manifest) << "}\n";
            return 0;
        }
        std::cout << "Compiler: " << compiler.command.front() << " ("
                  << compiler.family << ")\n";
        for (const auto &[name, value] : rows) {
            std::cout << "  " << name << ": " << capability_name(value) << "\n";
        }
        std::cout << "  standard library manifest: "
                  << (compiler.std_module_manifest.empty()
                          ? std::string("(option not supported)")
                          : compiler.std_module_manifest)
                  << "\n";
        std::cout << "Used: "
                  << (compiler.family == "clang"
                          ? "-fmodule-file=<name>=<bmi> for every interface "
                            "built from source; -fprebuilt-module-path for "
                            "prebuilt interfaces without a source. "
                            "-fmodules-driver is never used (the launcher "
                            "keeps its own persistent artifacts)."
                          : "-fmodules-ts with a -fmodule-mapper file naming "
                            "every interface (built or prebuilt).")
                  << "\n";
        return 0;
    }

    if (operation == "find") {
        if (arguments.empty()) {
            throw Error("modules find requires a module name", 2);
        }
        auto compiler = toolchain();
        ModuleResolver resolver(o, compiler, cache, log, policy);
        std::unique_ptr<PackageResolver> packages;
        bool found_all = true;
        Strings json_items;
        for (const auto &name : arguments) {
            if (name == "std" || name == "std.compat") {
                std::string why;
                auto units = standard_library_modules(compiler, why);
                auto it = std::ranges::find_if(units, [&](const auto &u) {
                    return u.provides.front() == name;
                });
                if (json_format) {
                    json_items.push_back(
                        "{\"name\":" + json::quote(name) + ",\"provider\":" +
                        (it == units.end()
                             ? std::string("null")
                             : "{\"origin\":\"toolchain\",\"interface\":" +
                                   json::quote(it->source.string()) + "}") +
                        ",\"note\":" + json::quote(why) + "}");
                } else if (it != units.end()) {
                    std::cout << name << ":\n  " << it->source.string()
                              << "\n    from: " << it->where << "\n";
                } else {
                    std::cout << name << ": not found: " << why << "\n";
                    auto hint = standard_library_suggestion(compiler);
                    if (!hint.empty()) {
                        std::cout << "  hint: " << hint << "\n";
                    }
                }
                found_all = found_all && it != units.end();
                continue;
            }
            auto search = resolver.find(name, fs::current_path(), {}, true);
            found_all = found_all && search.provider.has_value();
            PackageResolution flags;
            if (search.provider && !search.provider->packages.empty()) {
                if (!packages) {
                    packages = std::make_unique<PackageResolver>(
                        o, compiler, cache, log, policy);
                }
                packages->add_search_directories(
                    search.provider->pkg_config_path);
                flags = packages->resolve_modules(search.provider->packages);
            }
            if (json_format) {
                Strings shadowed;
                for (const auto &p : search.shadowed) {
                    shadowed.push_back(provider_json(p));
                }
                std::string list = "[";
                for (std::size_t i = 0; i < shadowed.size(); ++i) {
                    list += (i != 0 ? "," : "") + shadowed[i];
                }
                list += "]";
                json_items.push_back(
                    "{\"name\":" + json::quote(name) + ",\"provider\":" +
                    (search.provider ? provider_json(*search.provider)
                                     : std::string("null")) +
                    ",\"shadowed\":" + list +
                    ",\"rejected\":" + json_list(search.rejected) +
                    ",\"consulted\":" + json_list(search.consulted) +
                    ",\"cflags\":" + json_list(flags.cflags) +
                    ",\"libs\":" + json_list(flags.libs) + "}");
                continue;
            }
            std::cout << name << ":";
            if (!search.provider) {
                std::cout << " not found\n";
            } else {
                std::cout << "\n";
                describe(std::cout, *search.provider, "  ");
                if (!search.provider->packages.empty()) {
                    if (flags.confidence == Confidence::Reliable) {
                        std::cout << "    cflags:";
                        for (const auto &f : flags.cflags) {
                            std::cout << " " << f;
                        }
                        std::cout << "\n    libs:";
                        for (const auto &f : flags.libs) {
                            std::cout << " " << f;
                        }
                        std::cout << "\n";
                    } else {
                        std::cout << "    package flags unavailable: "
                                  << flags.message << "\n";
                    }
                }
            }
            for (const auto &p : search.shadowed) {
                std::cout << "  shadowed (lower precedence):\n";
                describe(std::cout, p, "    ");
            }
            for (const auto &r : search.rejected) {
                std::cout << "  rejected: " << r << "\n";
            }
            std::cout << "  searched:\n";
            for (const auto &c : search.consulted) {
                std::cout << "    " << c << "\n";
            }
            if (search.provider &&
                search.provider->origin == ProviderOrigin::Local) {
                std::cout << "  note: a file named after the module is "
                             "confirmed by scanning it when a script "
                             "imports it\n";
            }
        }
        if (json_format) {
            std::cout << "[";
            for (std::size_t i = 0; i < json_items.size(); ++i) {
                std::cout << (i != 0 ? "," : "") << json_items[i];
            }
            std::cout << "]\n";
        }
        if (o.metrics) {
            metrics::report(
                std::cerr,
                std::chrono::duration<double, std::milli>(Clock::now() - start)
                    .count());
        }
        log.report();
        return found_all ? 0 : 1;
    }

    if (operation == "list") {
        auto compiler = toolchain();
        ModuleResolver resolver(o, compiler, cache, log, policy);
        auto all = resolver.list();
        if (json_format) {
            std::cout << "[";
            for (std::size_t i = 0; i < all.size(); ++i) {
                std::cout << (i != 0 ? "," : "") << provider_json(all[i]);
            }
            std::cout << "]\n";
            return 0;
        }
        std::set<std::string> seen;
        for (const auto &p : all) {
            std::cout << p.name
                      << (seen.insert(p.name).second ? "" : " (shadowed)")
                      << "\n";
            describe(std::cout, p, "  ");
        }
        return 0;
    }

    if (operation == "refresh") {
        if (!arguments.empty()) {
            throw Error("modules refresh takes no arguments", 2);
        }
        auto compiler = toolchain();
        ModuleResolver resolver(o, compiler, cache, log, policy);
        resolver.refresh();
        std::cout << "module indexes cleared\n";
        return 0;
    }
    throw Error("modules: expected paths, capabilities, find, list or refresh",
                2);
}

} // namespace cxx
