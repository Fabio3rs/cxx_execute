#include "module_facade.hpp"
#include "json.hpp"
#include <algorithm>
#include <set>
#include <sstream>
#include <unordered_map>

namespace cxx::facade {
bool gcc14_redeclared(const Strings &path, const Entry &entry);
namespace {

std::string lower(std::string_view text) {
    std::string out(text);
    for (auto &c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string join_path(const Strings &path) {
    std::string out;
    for (const auto &part : path) {
        out += "::" + part;
    }
    return out;
}

// A namespace path as written in a namespace definition, inline
// namespaces marked ("a::inline v1").
std::string spell(const Strings &path, const std::vector<bool> &inline_path) {
    std::string out;
    for (std::size_t i = 0; i < path.size(); ++i) {
        if (i != 0) {
            out += "::";
        }
        if (i < inline_path.size() && inline_path[i]) {
            out += "inline ";
        }
        out += path[i];
    }
    return out;
}

// "::a::b" as written by the user, inline namespaces omitted or not.
std::string normalize_name(std::string_view name) {
    std::string out(name);
    if (!out.starts_with("::")) {
        out = "::" + out;
    }
    while (out.size() > 2 && out.ends_with("::")) {
        out.resize(out.size() - 2);
    }
    return out;
}

bool prefix_of(std::string_view prefix, std::string_view name) {
    return name == prefix ||
           (name.starts_with(prefix) && name.substr(prefix.size()).starts_with("::"));
}

bool reserved_identifier(std::string_view name) {
    return name.starts_with("__") ||
           (name.size() > 1 && name[0] == '_' &&
            std::isupper(static_cast<unsigned char>(name[1])) != 0);
}

// A variable whose type is const at top level (or constexpr) has internal
// linkage at namespace scope unless it is inline or extern.
bool const_object(const ast::Declaration &d) {
    if (d.constexpr_specified) {
        return true;
    }
    std::string_view type = d.type;
    if (type.ends_with(" const") || type.ends_with("*const") || type == "const") {
        return true;
    }
    return type.starts_with("const ") &&
           type.find_first_of("*&(") == std::string_view::npos;
}

bool internal_const_object(const ast::Declaration &d) {
    return d.kind == "VarDecl" && !d.inline_specified &&
           d.storage != "extern" && const_object(d);
}

bool covered_kind(std::string_view kind) {
    return kind == "StaticAssertDecl" || kind == "EmptyDecl" ||
           kind == "FullComment" || kind == "FileScopeAsmDecl" ||
           kind == "PragmaCommentDecl" || kind == "PragmaDetectMismatchDecl" ||
           kind == "TopLevelStmtDecl";
}

class Builder {
  public:
    Builder(const ast::Dump &dump, const Spec &spec,
            std::function<bool(const std::string &)> owned)
        : dump_(dump), spec_(spec), owned_(std::move(owned)) {
        for (const auto &name : spec.filters.namespaces) {
            namespaces_.push_back(normalize_name(name));
        }
        for (const auto &name : spec.filters.exclude) {
            exclude_.push_back(normalize_name(name));
        }
        for (const auto &suffix : spec.filters.private_suffixes) {
            private_suffixes_.push_back(lower(suffix));
        }
    }

    Facade run() {
        facade_.module_name = spec_.module_name;
        index();
        for (const auto &d : dump_.declarations) {
            if (!owned(d.file)) {
                continue;
            }
            if (d.kind == "UsingShadowDecl") {
                usings_.push_back(&d);
            } else if (d.kind == "UsingDirectiveDecl") {
                directives_.push_back(&d);
            } else {
                declaration(d);
            }
        }
        using_declarations();
        using_directives();
        dependencies();
        uncertain();
        finish();
        return std::move(facade_);
    }

  private:
    const ast::Dump &dump_;
    const Spec &spec_;
    std::function<bool(const std::string &)> owned_;
    std::unordered_map<std::string, bool> owned_cache_;
    Strings namespaces_, exclude_, private_suffixes_;
    Facade facade_;
    std::unordered_map<std::string, const ast::Declaration *> by_id_;
    std::unordered_map<std::string, const ast::Declaration *> namespace_by_id_;
    std::set<std::string> defining_namespaces_; // top-level, "" global
    struct Slot {
        std::vector<bool> inline_path;
        std::map<std::string, Entry> entries;
    };
    std::map<Strings, Slot> exports_;
    std::set<std::string> exported_targets_;
    std::set<std::string> targets_with_internal_linkage_;
    std::vector<const ast::Declaration *> usings_, directives_;
    std::vector<const ast::Declaration *> unresolved_usings_,
        unresolved_directives_;

    bool owned(const std::string &file) {
        if (file.empty()) {
            return false;
        }
        auto [it, inserted] = owned_cache_.try_emplace(file, false);
        if (inserted) {
            it->second = owned_(file);
        }
        return it->second;
    }

    void mark_internal_target(const ast::Declaration &d, const std::string &name) {
        auto path = d.scope;
        targets_with_internal_linkage_.insert(join_path(path) + "::" + name);
        // Qualified lookup also sees functions declared in inline namespaces.
        while (!path.empty() && d.inline_scope[path.size() - 1]) {
            path.pop_back();
            targets_with_internal_linkage_.insert(join_path(path) + "::" + name);
        }
    }

    void index() {
        for (const auto &d : dump_.declarations) {
            if (d.storage == "static" &&
                (d.kind == "FunctionDecl" || d.kind == "FunctionTemplateDecl")) {
                mark_internal_target(d, d.name);
            }
            if (!d.id.empty()) {
                by_id_.emplace(d.id, &d);
                if (d.kind == "NamespaceDecl") {
                    namespace_by_id_.emplace(d.id, &d);
                }
            }
            // A namespace is the package's when the package defines
            // something in it (forward declarations of another library's
            // classes do not count).
            if (d.kind == "NamespaceDecl" || d.implicit || !owned(d.file)) {
                continue;
            }
            // Forward declarations of classes do not count: a header may
            // declare another library's class (xml::parser in xlnt).
            bool defines =
                d.complete_definition || d.kind.ends_with("TemplateDecl") ||
                d.kind == "FunctionDecl" || d.kind == "VarDecl" ||
                d.kind == "TypedefDecl" || d.kind == "TypeAliasDecl" ||
                d.kind == "ConceptDecl" || d.kind == "EnumDecl" ||
                d.kind == "UsingDecl" || d.kind == "UsingDirectiveDecl";
            if (defines) {
                defining_namespaces_.insert(d.scope.empty() ? std::string()
                                                            : d.scope.front());
            }
        }
        for (const auto &d : dump_.declarations) {
            if (d.kind != "UsingShadowDecl") {
                continue;
            }
            auto target = by_id_.find(d.target);
            if (target != by_id_.end() && target->second->storage == "static") {
                mark_internal_target(d, target->second->name);
            }
        }
    }

    void exclude(const ast::Declaration &d, std::string reason,
                 std::string name = {}) {
        facade_.exclusions.push_back(
            {name.empty() ? qualified(d) : std::move(name), d.kind, d.file,
             d.line, std::move(reason)});
    }

    // Why names in this scope are not exported; empty when they may be.
    std::string scope_problem(const Strings &scope, const std::string &name,
                              bool through_using = false) {
        for (const auto &part : scope) {
            if (part.empty()) {
                return "internal linkage (anonymous namespace)";
            }
        }
        for (const auto &part : scope) {
            auto l = lower(part);
            for (const auto &suffix : private_suffixes_) {
                if (!through_using && l.ends_with(suffix)) {
                    return "implementation namespace '" + part + "'";
                }
            }
            if (reserved_identifier(part)) {
                return "reserved namespace '" + part + "'";
            }
        }
        auto full = join_path(scope) + "::" + name;
        for (const auto &prefix : exclude_) {
            if (prefix_of(prefix, full)) {
                return "excluded by the filter '" + prefix + "'";
            }
        }
        if (!through_using && !namespaces_.empty() &&
            std::ranges::none_of(namespaces_, [&](const std::string &p) {
                return prefix_of(p, full);
            })) {
            return "outside the selected namespaces";
        }
        auto top = scope.empty() ? std::string() : scope.front();
        if (!defining_namespaces_.contains(top)) {
            return top.empty() ? "declared in the global namespace, where "
                                 "the package defines nothing"
                               : "declares a name of namespace '" + top +
                                     "', which the package does not define";
        }
        return {};
    }

    void add(const Strings &path, const std::vector<bool> &inline_path,
             Entry entry) {
        auto &slot = exports_[path];
        slot.inline_path = inline_path;
        exported_targets_.insert(entry.target);
        slot.entries.try_emplace(entry.name, std::move(entry));
    }

    void declaration(const ast::Declaration &d) {
        if (d.kind == "NamespaceDecl" || d.kind == "LinkageSpecDecl") {
            return;
        }
        if (d.out_of_line) {
            ++facade_.covered["out-of-line definitions"];
            return;
        }
        if (d.kind.find("Specialization") != std::string::npos) {
            ++facade_.covered["template specializations (reached through "
                              "their primary template)"];
            return;
        }
        if (d.kind == "CXXDeductionGuideDecl" ||
            d.name.starts_with("<deduction guide for ")) {
            ++facade_.covered["deduction guides (follow their template)"];
            return;
        }
        if (d.kind == "UsingDecl") {
            ++facade_.covered["using-declarations (exported through the "
                              "names they introduce)"];
            return;
        }
        if (d.implicit) {
            ++facade_.covered["implicit declarations"];
            return;
        }
        if (covered_kind(d.kind)) {
            ++facade_.covered[d.kind];
            return;
        }
        if (d.kind == "NamespaceAliasDecl") {
            exclude(d, "namespace alias: a using-declaration cannot "
                       "re-export it (spell the namespace it names)");
            return;
        }
        if (d.kind == "EnumDecl" && !d.scoped_enum &&
            (d.name.empty() || d.name.front() == '<')) {
            // Enumerators of an unnamed unscoped enum are direct names of the
            // enclosing namespace (common C constant idiom, e.g. IFF_PNG).
            bool any = false;
            for (const auto &e : d.enumerators) {
                if (e.empty() || reserved_identifier(e)) {
                    continue;
                }
                if (!scope_problem(d.scope, e).empty()) {
                    continue;
                }
                add(d.scope, d.inline_scope,
                    {e, join_path(d.scope) + "::" + e,
                     join_path(d.scope) + "::" + e, "EnumConstantDecl", d.file,
                     d.line, true});
                any = true;
            }
            if (!any) {
                exclude(d, "unnamed declaration");
            }
            return;
        }
        if (d.name.empty() || d.name.front() == '<') {
            exclude(d, "unnamed declaration");
            return;
        }
        if (auto problem = scope_problem(d.scope, d.name); !problem.empty()) {
            exclude(d, problem);
            return;
        }
        if (d.storage == "static") {
            exclude(d, "internal linkage (static)");
            return;
        }
        if (internal_const_object(d)) {
            exclude(d, "internal linkage (namespace-scope const variable "
                       "that is not inline); an exported using-declaration "
                       "cannot name it");
            return;
        }
        if (reserved_identifier(d.name)) {
            exclude(d, "reserved identifier");
            return;
        }
        auto target = qualified(d);
        add(d.scope, d.inline_scope, {d.name, target, target, d.kind, d.file, d.line});
        if (d.kind == "EnumDecl" && !d.scoped_enum) {
            // Enumerators of an unscoped enumeration are names of the
            // enclosing namespace.
            for (const auto &e : d.enumerators) {
                add(d.scope, d.inline_scope,
                    {e, join_path(d.scope) + "::" + e,
                     join_path(d.scope) + "::" + e, "EnumConstantDecl", d.file,
                     d.line, false});
            }
        }
    }

    void using_declarations() {
        for (const auto *u : usings_) {
            auto it = by_id_.find(u->target);
            const auto *target = it == by_id_.end() ? nullptr : it->second;
            std::string name = target != nullptr ? target->name : u->name;
            auto shown = join_path(u->scope) + "::" + name;
            if (target == nullptr && spec_.precompiled_prefix) {
                if (!u->target_name.empty()) {
                    shown = join_path(u->scope) + "::" + u->target_name;
                }
                unresolved_usings_.push_back(u);
                exclude(*u,
                        "names a declaration outside the package's headers, "
                        "which is not exported",
                        shown);
                continue;
            }
            if (target == nullptr) {
                exclude(*u, "using-declaration of a name that is not at namespace scope", shown);
                continue;
            }
            if (auto problem = scope_problem(u->scope, name); !problem.empty()) {
                exclude(*u, problem, shown);
                continue;
            }
            auto target_name = qualified(*target);
            const bool public_using = spec_.export_public_usings &&
                owned(target->file) && target->storage != "static" &&
                !internal_const_object(*target) && !reserved_identifier(name) &&
                scope_problem(target->scope, name, true).empty();
            if (!exported_targets_.contains(target_name) && !public_using) {
                exclude(*u, "names " + target_name + ", which is not exported", shown);
                continue;
            }
            // The entry of what it names gives the declaration finally named.
            std::string declaration = target_name;
            for (const auto &[path, slot] : exports_) {
                if (auto it2 = slot.entries.find(target->name);
                    it2 != slot.entries.end() && it2->second.target == target_name) {
                    declaration = it2->second.declaration;
                }
            }
            add(u->scope, u->inline_scope,
                {name, shown, declaration, target->kind, u->file, u->line});
        }
    }

    // A using-directive cannot be exported: each name it makes visible is
    // re-declared in the directive's namespace (directives may chain).
    void using_directives() {
        std::set<const ast::Declaration *> reported;
        for (std::size_t round = 0; round <= directives_.size(); ++round) {
            bool changed = false;
            for (const auto *u : directives_) {
                auto it = namespace_by_id_.find(u->nominated);
                if (it == namespace_by_id_.end() && spec_.precompiled_prefix) {
                    if (reported.insert(u).second) {
                        unresolved_directives_.push_back(u);
                        exclude(*u,
                                "using-directive naming a namespace outside "
                                "the package's headers, which exports nothing",
                                "using namespace " + u->nominated_name +
                                    " in " + join_path(u->scope));
                    }
                    continue;
                }
                if (it == namespace_by_id_.end()) {
                    if (reported.insert(u).second) {
                        exclude(*u, "using-directive naming an unknown namespace",
                                "using namespace in " + join_path(u->scope));
                    }
                    continue;
                }
                auto nominated = it->second->scope;
                nominated.push_back(it->second->name);
                auto shown = "using namespace " + join_path(nominated) +
                             " in " + join_path(u->scope);
                if (auto problem = scope_problem(u->scope, "");
                    !problem.empty()) {
                    if (reported.insert(u).second) {
                        exclude(*u, problem, shown);
                    }
                    continue;
                }
                std::vector<Entry> found;
                for (const auto &[path, slot] : exports_) {
                    // Names of the nominated namespace and of the inline
                    // namespaces nested in it.
                    if (path.size() < nominated.size() ||
                        !std::equal(nominated.begin(), nominated.end(),
                                    path.begin())) {
                        continue;
                    }
                    bool through_inline = true;
                    for (std::size_t i = nominated.size(); i < path.size(); ++i) {
                        through_inline = through_inline && slot.inline_path[i];
                    }
                    if (!through_inline) {
                        continue;
                    }
                    for (const auto &[name, entry] : slot.entries) {
                        found.push_back(entry);
                    }
                }
                if (found.empty() && round == directives_.size() &&
                    reported.insert(u).second) {
                    exclude(*u, "the namespace it nominates exports nothing", shown);
                }
                for (auto &entry : found) {
                    auto &slot = exports_[u->scope];
                    slot.inline_path = u->inline_scope;
                    if (!slot.entries.contains(entry.name)) {
                        entry.file = u->file;
                        entry.line = u->line;
                        slot.entries.emplace(entry.name, entry);
                        changed = true;
                    }
                }
            }
            if (!changed) {
                break;
            }
        }
    }

    void dependencies() {
        for (const auto &wanted : spec_.filters.export_dependencies) {
            auto name = normalize_name(wanted);
            const ast::Declaration *found = nullptr;
            for (const auto &d : dump_.declarations) {
                if (d.implicit || d.out_of_line || d.name.empty() ||
                    d.kind == "NamespaceDecl" ||
                    d.kind.find("Specialization") != std::string::npos) {
                    continue;
                }
                Strings visible;
                for (std::size_t i = 0; i < d.scope.size(); ++i) {
                    if (!d.inline_scope[i]) {
                        visible.push_back(d.scope[i]);
                    }
                }
                if (join_path(visible) + "::" + d.name == name ||
                    qualified(d) == name) {
                    found = &d;
                    if (d.complete_definition) {
                        break;
                    }
                }
            }
            if (found == nullptr) {
                facade_.exclusions.push_back(
                    {name, "", "", 0,
                     "requested with --export-dependency but not declared by "
                     "the headers"});
                continue;
            }
            add(found->scope, found->inline_scope,
                {found->name, qualified(*found), qualified(*found), found->kind,
                 found->file, found->line});
            facade_.notes.push_back("re-exported dependency name " +
                                    qualified(*found) + " (requested)");
        }
    }

    // The complete dump resolves these references; they could only matter
    // if they named something exported.
    void uncertain() {
        for (const auto *u : unresolved_usings_) {
            const auto &name =
                u->target_name.empty() ? u->name : u->target_name;
            for (const auto &[path, slot] : exports_) {
                if (slot.entries.contains(name)) {
                    facade_.uncertain.push_back(
                        "using-declaration of " + name + " (" + u->file + ":" +
                        std::to_string(u->line) + "): " + join_path(path) +
                        "::" + name + " is exported");
                    break;
                }
            }
        }
        for (const auto *u : unresolved_directives_) {
            for (const auto &[path, slot] : exports_) {
                if (std::ranges::find(path, u->nominated_name) != path.end()) {
                    facade_.uncertain.push_back(
                        "using-directive of " + u->nominated_name + " (" +
                        u->file + ":" + std::to_string(u->line) +
                        "): names are exported in " + join_path(path));
                    break;
                }
            }
        }
    }

    void finish() {
        std::size_t gcc14 = 0;
        for (auto &[path, slot] : exports_) {
            Namespace ns{path, slot.inline_path, {}};
            for (auto &[name, entry] : slot.entries) {
                if (targets_with_internal_linkage_.contains(entry.target) ||
                    targets_with_internal_linkage_.contains(entry.declaration)) {
                    facade_.exclusions.push_back(
                        {join_path(path) + "::" + name, entry.kind, entry.file,
                         entry.line, "exported using would name a function with internal linkage"});
                    continue;
                }
                if (gcc14_redeclared(path, entry)) {
                    ++gcc14;
                }
                ns.entries.push_back(std::move(entry));
            }
            if (!ns.entries.empty()) {
                facade_.namespaces.push_back(std::move(ns));
            }
        }
        facade_.notes.push_back(
            "macros are not exported by named modules: include the package's "
            "headers where its macros are needed");
        if (gcc14 != 0) {
            facade_.notes.push_back(
                std::to_string(gcc14) +
                " class template(s) re-declared in another namespace are "
                "omitted there with GCC < 15, whose class template argument "
                "deduction fails through such a using-declaration; their "
                "own namespace exports them");
        }
    }
};

bool identifier(std::string_view text) {
    if (text.empty() || std::isdigit(static_cast<unsigned char>(text[0])) != 0) {
        return false;
    }
    return std::ranges::all_of(text, [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
    });
}

} // namespace

// GCC 14 fails class template argument deduction through an exported
// using-declaration that brings a class template into another namespace.
bool gcc14_redeclared(const Strings &path, const Entry &entry) {
    if (entry.kind != "ClassTemplateDecl") {
        return false;
    }
    std::string prefix;
    for (const auto &part : path) {
        prefix += "::" + part;
    }
    auto rest = std::string_view(entry.declaration);
    return !rest.starts_with(prefix + "::") ||
           rest.substr(prefix.size() + 2).find("::") != std::string_view::npos;
}

std::string qualified(const ast::Declaration &declaration) {
    return join_path(declaration.scope) + "::" + declaration.name;
}

bool valid_module_name(std::string_view name) {
    if (name.empty() || name == "std" || name.starts_with("std.") ||
        (name.starts_with("std") && name.size() > 3 &&
         std::isdigit(static_cast<unsigned char>(name[3])) != 0)) {
        return false;
    }
    std::size_t start = 0;
    for (;;) {
        auto dot = name.find('.', start);
        auto part = name.substr(start, dot == std::string_view::npos
                                           ? std::string_view::npos
                                           : dot - start);
        if (!identifier(part) || part == "module" || part == "import" ||
            part == "export") {
            return false;
        }
        if (dot == std::string_view::npos) {
            return true;
        }
        start = dot + 1;
    }
}

std::size_t Facade::exported() const {
    std::size_t total = 0;
    for (const auto &ns : namespaces) {
        total += ns.entries.size();
    }
    return total;
}

std::string Facade::interface_unit(const Spec &spec,
                                   std::string_view header,
                                   std::string_view after_module_decl,
                                   std::string_view before_module_decl) const {
    std::ostringstream out;
    if (!header.empty()) {
        std::istringstream lines{std::string(header)};
        for (std::string line; std::getline(lines, line);) {
            out << (line.empty() ? "//" : "// " + line) << '\n';
        }
    }
    out << "module;\n";
    for (const auto &line : spec.prelude) {
        out << line << '\n';
    }
    for (const auto &h : spec.headers) {
        out << "#include " << h << '\n';
    }
    out << before_module_decl;
    out << "\nexport module " << module_name << ";\n";
    if (!after_module_decl.empty()) {
        out << after_module_decl;
    }
    std::string sanitized_mod;
    for (char ch : module_name) {
        sanitized_mod +=
            (std::isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '_')
                ? ch
                : '_';
    }
    if (sanitized_mod.empty() ||
        std::isdigit(static_cast<unsigned char>(sanitized_mod[0])) != 0) {
        sanitized_mod = "m_" + sanitized_mod;
    }
    const std::string enum_detail_ns =
        "cxx_make_module_" + sanitized_mod + "_enum_detail";
    const std::string enum_inline_ns =
        "cxx_make_module_" + sanitized_mod + "_enums";
    if (spec.gcc14_unnamed_enums) {
        std::vector<std::string> targets;
        for (const auto &ns : namespaces) {
            for (const auto &entry : ns.entries) {
                if (entry.unnamed_enum_enumerator) {
                    targets.push_back(entry.target);
                }
            }
        }
        if (!targets.empty()) {
            out << "\n#if defined(__GNUC__) && !defined(__clang__) && "
                   "__GNUC__ < 15\n"
                << "namespace " << enum_detail_ns << " {\n";
            for (std::size_t i = 0; i < targets.size(); ++i) {
                out << "inline constexpr auto e_" << i << " = +" << targets[i]
                    << ";\n";
            }
            out << "} // namespace " << enum_detail_ns << "\n#endif\n";
        }
    }
    std::size_t enum_idx = 0;
    for (const auto &ns : namespaces) {
        out << '\n';
        auto spelled = spell(ns.path, ns.inline_path);
        out << (ns.path.empty() ? std::string("export {")
                                : "export namespace " + spelled + " {")
            << '\n';
        std::vector<std::pair<std::string, std::size_t>> gcc14_enums;
        for (const auto &entry : ns.entries) {
            if (spec.gcc14_unnamed_enums && entry.unnamed_enum_enumerator) {
                gcc14_enums.emplace_back(entry.name, enum_idx++);
                out << "#if !defined(__GNUC__) || defined(__clang__) || "
                       "__GNUC__ >= 15\n"
                    << "using " << entry.target << ";\n#endif\n";
                continue;
            }
            bool gcc14 = gcc14_redeclared(ns.path, entry);
            if (gcc14) {
                out << "#if !defined(__GNUC__) || defined(__clang__) || "
                       "__GNUC__ >= 15\n";
            }
            out << "using " << entry.target << ";\n";
            if (gcc14) {
                out << "#endif\n";
            }
        }
        if (!gcc14_enums.empty()) {
            out << "#if defined(__GNUC__) && !defined(__clang__) && "
                   "__GNUC__ < 15\n"
                << "inline namespace " << enum_inline_ns << " {\n";
            for (const auto &[ename, idx] : gcc14_enums) {
                out << "inline constexpr auto " << ename << " = ::"
                    << enum_detail_ns << "::e_" << idx << ";\n";
            }
            out << "} // inline namespace " << enum_inline_ns << "\n#endif\n";
        }
        out << (ns.path.empty() ? std::string("}")
                                : "} // namespace " + spelled)
            << '\n';
    }
    return out.str();
}

std::string Facade::report() const {
    std::ostringstream out;
    out << "{\n    \"module\": " << json::quote(module_name)
        << ",\n    \"exported\": " << exported() << ",\n    \"exports\": [";
    const char *sep = "\n";
    for (const auto &ns : namespaces) {
        for (const auto &e : ns.entries) {
            out << sep << "      {\"name\": "
                << json::quote(join_path(ns.path) + "::" + e.name)
                << ", \"target\": " << json::quote(e.target)
                << ", \"kind\": " << json::quote(e.kind)
                << ", \"file\": " << json::quote(e.file)
                << ", \"line\": " << e.line << '}';
            sep = ",\n";
        }
    }
    out << "\n    ],\n    \"exclusions\": [";
    sep = "\n";
    for (const auto &e : exclusions) {
        out << sep << "      {\"name\": " << json::quote(e.name)
            << ", \"kind\": " << json::quote(e.kind)
            << ", \"file\": " << json::quote(e.file)
            << ", \"line\": " << e.line
            << ", \"reason\": " << json::quote(e.reason) << '}';
        sep = ",\n";
    }
    out << "\n    ],\n    \"covered\": {";
    sep = "\n";
    for (const auto &[what, count] : covered) {
        out << sep << "      " << json::quote(what) << ": " << count;
        sep = ",\n";
    }
    out << "\n    },\n    \"notes\": [";
    sep = "\n";
    for (const auto &note : notes) {
        out << sep << "      " << json::quote(note);
        sep = ",\n";
    }
    out << "\n    ]\n  }";
    return out.str();
}

Facade build(const ast::Dump &dump, const Spec &spec,
             const std::function<bool(const std::string &)> &owned) {
    if (!valid_module_name(spec.module_name)) {
        throw Error("invalid module name '" + spec.module_name + "'", 2);
    }
    std::function<bool(const std::string &)> test = owned;
    if (!test) {
        Strings roots;
        for (const auto &root : spec.roots) {
            std::error_code ec;
            auto canonical = fs::weakly_canonical(absolute(root), ec);
            roots.push_back((ec ? absolute(root) : canonical).string());
        }
        test = [roots](const std::string &file) {
            std::error_code ec;
            auto path = fs::weakly_canonical(absolute(file), ec);
            if (ec) {
                return false;
            }
            return std::ranges::any_of(roots, [&](const std::string &root) {
                return within(path, root);
            });
        };
    }
    return Builder(dump, spec, std::move(test)).run();
}

} // namespace cxx::facade

namespace cxx::facade {

std::set<std::string> exported_names(const Facade &facade) {
    std::set<std::string> names;
    for (const auto &ns : facade.namespaces) {
        std::string prefix;
        for (const auto &p : ns.path) {
            prefix += "::" + p;
        }
        for (const auto &e : ns.entries) {
            names.insert(prefix + "::" + e.name);
        }
    }
    return names;
}

std::set<std::string> interface_exports(const ast::Dump &dump,
                                        const fs::path &interface) {
    std::error_code ec;
    const auto wanted = fs::weakly_canonical(interface, ec);
    std::map<std::string, bool, std::less<>> in_interface;
    auto here = [&](const std::string &file) {
        auto [it, fresh] = in_interface.try_emplace(file, false);
        if (fresh) {
            std::error_code e;
            it->second = fs::weakly_canonical(file, e) == wanted;
        }
        return it->second;
    };
    std::set<std::string> names;
    for (const auto &d : dump.declarations) {
        if (!d.exported || d.name.empty() || d.implicit || d.out_of_line ||
            d.kind == "NamespaceDecl" || d.kind == "UsingShadowDecl" ||
            d.kind == "UsingDirectiveDecl" || !here(d.file)) {
            continue;
        }
        // A using-declaration's name is written qualified: the last
        // component is the name it introduces (operator names may contain
        // "::" only before "operator").
        std::string_view name = d.name;
        if (d.kind == "UsingDecl") {
            auto end = name.find("operator");
            auto cut = name.rfind("::", end == std::string_view::npos ? name.size() : end);
            if (cut != std::string_view::npos) {
                name.remove_prefix(cut + 2);
            }
        }
        std::string qualified;
        for (const auto &s : d.scope) {
            qualified += "::" + s;
        }
        names.insert(qualified + "::" + std::string(name));
    }
    return names;
}

} // namespace cxx::facade
