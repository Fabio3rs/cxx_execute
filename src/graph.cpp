#include "json.hpp"
#include "scan.hpp"
#include <algorithm>
#include <map>
#include <set>
#include <sstream>

namespace cxx {
namespace {
bool module_edge(const ModuleReference &m) {
    return m.kind != ModuleKind::HeaderUnit;
}

std::map<std::string, std::vector<std::size_t>>
providers(const std::vector<DependencyScanResult> &units) {
    std::map<std::string, std::vector<std::size_t>> out;
    for (std::size_t i = 0; i < units.size(); ++i) {
        for (const auto &p : units[i].provides) {
            if (module_edge(p)) {
                out[p.name].push_back(i);
            }
        }
    }
    return out;
}

std::string module_kind_name(ModuleKind kind) {
    switch (kind) {
    case ModuleKind::Named:
        return "named";
    case ModuleKind::Partition:
        return "partition";
    case ModuleKind::HeaderUnit:
        return "header-unit";
    }
    return "named";
}

std::string dot_id(std::string_view text) {
    std::string out = "\"";
    for (char c : text) {
        if (c == '\n') {
            out += "\\n"; // a line break inside a label
            continue;
        }
        if (c == '"' || c == '\\') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    return out + "\"";
}
} // namespace

std::string_view problem_name(GraphProblemKind kind) {
    switch (kind) {
    case GraphProblemKind::MissingProvider:
        return "missing-provider";
    case GraphProblemKind::DuplicateProvider:
        return "duplicate-provider";
    case GraphProblemKind::ModuleCycle:
        return "module-cycle";
    case GraphProblemKind::PartitionMismatch:
        return "partition-mismatch";
    case GraphProblemKind::UnresolvedDependency:
        return "unresolved-dependency";
    case GraphProblemKind::ToolchainMismatch:
        return "toolchain-mismatch";
    case GraphProblemKind::IncompleteScan:
        return "incomplete-scan";
    }
    return "unknown";
}

std::vector<std::size_t> DependencyGraph::module_order() const {
    const auto provided = providers(units);
    // Edges provider -> user, only where the provider is unambiguous.
    std::vector<std::set<std::size_t>> users(units.size());
    std::vector<std::size_t> pending(units.size(), 0);
    for (std::size_t i = 0; i < units.size(); ++i) {
        for (const auto &r : units[i].requires_modules) {
            auto p = provided.find(r.name);
            if (!module_edge(r) || p == provided.end() ||
                p->second.size() != 1 || p->second.front() == i) {
                continue;
            }
            if (users[p->second.front()].insert(i).second) {
                ++pending[i];
            }
        }
    }
    std::vector<std::size_t> order;
    std::set<std::size_t> ready;
    for (std::size_t i = 0; i < units.size(); ++i) {
        if (pending[i] == 0) {
            ready.insert(i);
        }
    }
    while (!ready.empty()) {
        auto next = *ready.begin(); // deterministic: lowest index first
        ready.erase(ready.begin());
        order.push_back(next);
        for (auto user : users[next]) {
            if (--pending[user] == 0) {
                ready.insert(user);
            }
        }
    }
    if (order.size() != units.size()) {
        return {};
    }
    return order;
}

std::vector<GraphProblem> DependencyGraph::problems() const {
    std::vector<GraphProblem> out;
    for (const auto &u : units) {
        if (u.status != ScanStatus::Complete) {
            out.push_back(
                {GraphProblemKind::IncompleteScan,
                 u.source + ": " + std::string(status_name(u.status))});
        }
        for (const auto &m : u.missing) {
            out.push_back({GraphProblemKind::UnresolvedDependency,
                           u.source + ": " + m.spelling});
        }
    }

    std::set<std::string> distinct(toolchains.begin(), toolchains.end());
    if (distinct.size() > 1) {
        out.push_back(
            {GraphProblemKind::ToolchainMismatch,
             std::to_string(distinct.size()) + " toolchains among the units"});
    }

    const auto provided = providers(units);
    for (const auto &[name, list] : provided) {
        if (list.size() > 1) {
            std::string detail = name + " provided by";
            for (auto i : list) {
                detail += " " + units[i].source;
            }
            out.push_back({GraphProblemKind::DuplicateProvider, detail});
        }
    }

    for (const auto &u : units) {
        std::set<std::string> own;
        for (const auto &p : u.provides) {
            own.insert(p.primary());
        }
        for (const auto &r : u.requires_modules) {
            if (r.kind == ModuleKind::HeaderUnit) {
                if (r.source_path.empty()) {
                    out.push_back({GraphProblemKind::UnresolvedDependency,
                                   u.source + ": header unit " + r.name});
                }
                continue;
            }
            if (!provided.contains(r.name) && !external.contains(r.name)) {
                // The standard library modules are built from the
                // toolchain's sources, which nothing here provides.
                const bool standard = r.name == "std" || r.name == "std.compat";
                out.push_back(
                    {GraphProblemKind::MissingProvider,
                     u.source + " imports " + r.name +
                         (standard ? " (the standard library module must be "
                                     "built from the toolchain's sources: "
                                     "libc++ std.cppm, or GCC 15 "
                                     "--compile-std-module)"
                                   : "")});
            }
            // A partition belongs to its module: only units of that module
            // may import it. Units that provide nothing are not judged (an
            // implementation unit's module is not in P1689).
            if (r.kind == ModuleKind::Partition && !own.empty() &&
                !own.contains(r.primary())) {
                out.push_back({GraphProblemKind::PartitionMismatch,
                               u.source + " (module " + *own.begin() +
                                   ") imports partition " + r.name});
            }
        }
    }

    if (!units.empty() && module_order().empty()) {
        // Report the units still waiting after every orderable unit.
        const auto order_provided = providers(units);
        std::vector<int> state(units.size(), 0);
        std::vector<std::size_t> stack;
        std::string cycle;
        std::function<bool(std::size_t)> visit = [&](std::size_t i) {
            state[i] = 1;
            stack.push_back(i);
            for (const auto &r : units[i].requires_modules) {
                auto p = order_provided.find(r.name);
                if (!module_edge(r) || p == order_provided.end() ||
                    p->second.size() != 1 || p->second.front() == i) {
                    continue;
                }
                auto next = p->second.front();
                if (state[next] == 1) {
                    auto from = std::ranges::find(stack, next);
                    for (auto it = from; it != stack.end(); ++it) {
                        cycle += units[*it].source + " -> ";
                    }
                    cycle += units[next].source;
                    return true;
                }
                if (state[next] == 0 && visit(next)) {
                    return true;
                }
            }
            stack.pop_back();
            state[i] = 2;
            return false;
        };
        for (std::size_t i = 0; i < units.size() && cycle.empty(); ++i) {
            if (state[i] == 0) {
                visit(i);
            }
        }
        out.push_back({GraphProblemKind::ModuleCycle, cycle});
    }
    return out;
}

std::string DependencyGraph::json() const {
    auto strings = [](const Strings &list) {
        std::string out = "[";
        for (std::size_t i = 0; i < list.size(); ++i) {
            out += (i != 0 ? "," : "") + json::quote(list[i]);
        }
        return out + "]";
    };
    auto modules = [](const std::vector<ModuleReference> &list) {
        std::string out = "[";
        for (std::size_t i = 0; i < list.size(); ++i) {
            const auto &m = list[i];
            out += std::string(i != 0 ? "," : "") +
                   "{\"name\":" + json::quote(m.name) +
                   ",\"kind\":" + json::quote(module_kind_name(m.kind)) +
                   ",\"interface\":" + (m.interface ? "true" : "false");
            if (!m.source_path.empty()) {
                out += ",\"source-path\":" + json::quote(m.source_path);
            }
            if (!m.lookup.empty()) {
                out += ",\"lookup-method\":" + json::quote(m.lookup);
            }
            out += "}";
        }
        return out + "]";
    };

    std::string out = "{\"units\":[";
    for (std::size_t u = 0; u < units.size(); ++u) {
        const auto &r = units[u];
        out += std::string(u != 0 ? "," : "") +
               "{\"source\":" + json::quote(r.source) +
               ",\"backend\":" + json::quote(r.backend) +
               ",\"scanner\":" + json::quote(r.scanner) +
               ",\"status\":" + json::quote(status_name(r.status)) +
               ",\"cached\":" + (r.cached ? "true" : "false") + ",\"files\":[";
        for (std::size_t i = 0; i < r.files.size(); ++i) {
            const auto &f = r.files[i];
            out += std::string(i != 0 ? "," : "") +
                   "{\"path\":" + json::quote(f.path) +
                   ",\"role\":" + json::quote(role_name(f.role)) +
                   ",\"evidence\":" +
                   (f.evidence == Evidence::Observed ? "\"observed\""
                                                     : "\"inferred\"") +
                   "}";
        }
        out += "],\"provides\":" + modules(r.provides) +
               ",\"requires\":" + modules(r.requires_modules) +
               ",\"missing\":[";
        for (std::size_t i = 0; i < r.missing.size(); ++i) {
            out += std::string(i != 0 ? "," : "") +
                   "{\"spelling\":" + json::quote(r.missing[i].spelling) +
                   ",\"reason\":" + json::quote(r.missing[i].reason) + "}";
        }
        out += "],\"diagnostics\":" + strings(r.diagnostics) + "}";
    }
    out += "],\"module-order\":";
    Strings order;
    for (auto i : module_order()) {
        order.push_back(units[i].source);
    }
    out += strings(order) + ",\"problems\":[";
    auto list = problems();
    for (std::size_t i = 0; i < list.size(); ++i) {
        out += std::string(i != 0 ? "," : "") +
               "{\"kind\":" + json::quote(problem_name(list[i].kind)) +
               ",\"detail\":" + json::quote(list[i].detail) + "}";
    }
    return out + "]}\n";
}

std::string DependencyGraph::dot() const {
    std::ostringstream out;
    out << "digraph dependencies {\n  rankdir=LR;\n";
    for (const auto &u : units) {
        out << "  " << dot_id(u.source) << " [shape=box,label="
            << dot_id(fs::path(u.source).filename().string() + "\n" +
                      std::string(status_name(u.status)))
            << "];\n";
        std::size_t system = 0;
        for (const auto &f : u.files) {
            if (f.role == FileRole::Source) {
                continue;
            }
            if (f.role == FileRole::SystemHeader ||
                f.role == FileRole::ToolchainResource) {
                ++system;
                continue;
            }
            out << "  " << dot_id(u.source) << " -> " << dot_id(f.path)
                << " [label=" << dot_id(role_name(f.role)) << "];\n";
        }
        if (system != 0) {
            auto node = u.source + "#system";
            out << "  " << dot_id(node) << " [shape=note,label=\"" << system
                << " system headers\"];\n  " << dot_id(u.source) << " -> "
                << dot_id(node) << ";\n";
        }
        for (const auto &m : u.missing) {
            out << "  " << dot_id("missing:" + m.spelling)
                << " [color=red,label=" << dot_id(m.spelling + " (missing)")
                << "];\n  " << dot_id(u.source) << " -> "
                << dot_id("missing:" + m.spelling) << " [color=red];\n";
        }
        for (const auto &p : u.provides) {
            out << "  " << dot_id("module:" + p.name)
                << " [shape=ellipse,label=" << dot_id(p.name) << "];\n  "
                << dot_id(u.source) << " -> " << dot_id("module:" + p.name)
                << " [label=provides];\n";
        }
        for (const auto &r : u.requires_modules) {
            out << "  " << dot_id("module:" + r.name)
                << " [shape=ellipse,label=" << dot_id(r.name) << "];\n  "
                << dot_id("module:" + r.name) << " -> " << dot_id(u.source)
                << " [style=dashed,label=required];\n";
        }
    }
    out << "}\n";
    return out.str();
}

std::string DependencyGraph::text() const {
    std::ostringstream out;
    for (const auto &u : units) {
        out << u.source << "\n  status: " << status_name(u.status)
            << (u.cached ? " (cached)" : "") << "\n  backend: " << u.backend
            << " — " << u.scanner << "\n";
        std::map<std::string_view, std::size_t> counts;
        for (const auto &f : u.files) {
            ++counts[role_name(f.role)];
        }
        for (const auto &f : u.files) {
            if (f.role != FileRole::SystemHeader &&
                f.role != FileRole::ToolchainResource) {
                out << "  " << role_name(f.role) << ": " << f.path
                    << (f.evidence == Evidence::Inferred ? " (inferred)" : "")
                    << "\n";
            }
        }
        out << "  system headers: " << counts["system-header"]
            << ", toolchain resources: " << counts["toolchain-resource"]
            << "\n";
        for (const auto &p : u.provides) {
            out << "  provides: " << p.name << " (" << module_kind_name(p.kind)
                << (p.interface ? ", interface" : "") << ")\n";
        }
        for (const auto &r : u.requires_modules) {
            out << "  requires: " << r.name << " (" << module_kind_name(r.kind)
                << ")\n";
        }
        for (const auto &m : u.missing) {
            out << "  missing: " << m.spelling << " — " << m.reason << "\n";
        }
        for (const auto &d : u.diagnostics) {
            out << "  note: " << d << "\n";
        }
    }
    auto order = module_order();
    if (units.size() > 1 && !order.empty()) {
        out << "module order:";
        for (auto i : order) {
            out << " " << fs::path(units[i].source).filename().string();
        }
        out << "\n";
    }
    for (const auto &p : problems()) {
        out << "problem: " << problem_name(p.kind) << ": " << p.detail << "\n";
    }
    return out.str();
}

} // namespace cxx
