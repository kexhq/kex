#include "type_unions.hxx"

#include "../common/mangle.hxx"
#include "resolve_core.hxx"
#include "types.hxx"

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace kex::semantic {

namespace {

// What a declared type is, as far as a union's member goes.
struct Declared {
    std::string_view file;
    // It takes type arguments, so its name alone is no type (`List`).
    bool generic = false;
};

using DeclaredTypes = std::unordered_map<std::string, std::vector<Declared>>;

template <typename Items>
auto collectDeclared(const Items& items, const std::string& module, DeclaredTypes& out) -> void {
    for (const auto& item : items) {
        std::visit(
            [&](const auto& node) {
                using T = std::decay_t<decltype(*node)>;
                if (!node) {
                    return;
                }
                if constexpr (
                    std::is_same_v<T, ast::TypeDef> || std::is_same_v<T, ast::RecordDef> ||
                    std::is_same_v<T, ast::TraitDef>) {
                    out[kex::mangle::qualify(module, node->name)].push_back(
                        {node->location.file, !node->typeParams.empty()});
                } else if constexpr (std::is_same_v<T, ast::ModuleDef>) {
                    collectDeclared(node->body, ast::nestedModulePath(module, node->name), out);
                } else if constexpr (
                    std::is_same_v<T, ast::VisibilityBlock> ||
                    std::is_same_v<T, ast::CompiledBlock>) {
                    collectDeclared(node->items, module, out);
                }
            },
            item);
    }
}

class UnionPass {
public:
    UnionPass(const ast::Program& program, const ImportedInterfaces* imported)
        : m_imported(imported) {
        collectDeclared(program.items, {}, m_declared);
    }

    template <typename Items>
    auto walk(const Items& items, const std::string& module) -> void {
        const auto outer = m_usings.size();
        for (const auto& item : items) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(*node)>;
                    if (!node) {
                        return;
                    }
                    if constexpr (std::is_same_v<T, ast::UsingBlock>) {
                        if (node->body.empty()) {
                            m_usings.push_back(node.get());
                        }
                    } else if constexpr (std::is_same_v<T, ast::TypeDef>) {
                        node->namesTypes = namesOnlyTypes(*node, module);
                    } else if constexpr (std::is_same_v<T, ast::ModuleDef>) {
                        walk(node->body, ast::nestedModulePath(module, node->name));
                    } else if constexpr (
                        std::is_same_v<T, ast::VisibilityBlock> ||
                        std::is_same_v<T, ast::CompiledBlock>) {
                        walk(node->items, module);
                    }
                },
                item);
        }
        m_usings.resize(outer);
    }

private:
    auto namesOnlyTypes(const ast::TypeDef& def, const std::string& module) const -> bool {
        if (def.isDistinct || !def.variants || def.variants->size() < 2) {
            return false;
        }
        return std::all_of(def.variants->begin(), def.variants->end(), [&](const auto& variant) {
            const auto* name = variant ? std::get_if<ast::TypeName>(&variant->kind) : nullptr;
            return name && name->parts.size() == 1 && namesType(name->parts.front(), def, module);
        });
    }

    auto
    namesType(const std::string& name, const ast::TypeDef& def, const std::string& module) const
        -> bool {
        // Its own name is a constructor spelled like the type.
        if (name == def.name) {
            return false;
        }
        if (std::find(def.typeParams.begin(), def.typeParams.end(), name) != def.typeParams.end()) {
            return true;
        }
        const Declared* own = nullptr;
        const auto declaredHere = [&](const std::string& identity) {
            const auto found = m_declared.find(identity);
            if (found == m_declared.end()) {
                return false;
            }
            own = &found->second.front();
            return true;
        };
        if (!module.empty() && resolve_core::resolveInScopes(module, name, declaredHere)) {
            return !own->generic;
        }
        // At the top level, a file's own.
        if (const auto found = m_declared.find(name); found != m_declared.end()) {
            for (const auto& declared : found->second) {
                if (declared.file == def.location.file) {
                    return !declared.generic;
                }
            }
        }
        for (const auto* import : m_usings) {
            if (import->alias || import->location.file != def.location.file ||
                !resolve_core::usingSelectsName(name, import->onlyNames, import->exceptNames)) {
                continue;
            }
            const auto identity = kex::mangle::qualify(import->module.dotted(), name);
            if (declaredHere(identity)) {
                return !own->generic;
            }
            if (m_imported && m_imported->typeNames.contains(identity)) {
                return !takesArguments(identity);
            }
        }
        return signatureBuiltinType(name) || preludeDeclares(name);
    }

    // A type every program has by its bare name.
    auto preludeDeclares(const std::string& name) const -> bool {
        if (!m_imported) {
            return false;
        }
        // A module's type is listed by its last name as well, which says
        // nothing of who may write it: only the top level's own count, and
        // those of a module every program has.
        const auto topLevel =
            m_imported->recordArities.contains(name) || m_imported->typeAliases.contains(name) ||
            std::any_of(
                m_imported->adts.begin(), m_imported->adts.end(),
                [&](const auto& adt) { return adt.module.empty() && adt.name == name; }) ||
            std::any_of(
                m_imported->traits.begin(), m_imported->traits.end(),
                [&](const auto& trait) { return trait.name == name; });
        if (topLevel) {
            return !takesArguments(name);
        }
        return std::any_of(
            m_imported->modules.begin(), m_imported->modules.end(), [&](const auto& entry) {
                const auto identity = kex::mangle::qualify(entry.first, name);
                return entry.second.automaticImport && m_imported->typeNames.contains(identity) &&
                       !takesArguments(identity);
            });
    }

    auto takesArguments(const std::string& identity) const -> bool {
        const auto arity = m_imported->typeArities.find(identity);
        return arity != m_imported->typeArities.end() && arity->second > 0;
    }

    const ImportedInterfaces* m_imported;
    DeclaredTypes m_declared;
    std::vector<const ast::UsingBlock*> m_usings;
};

} // namespace

auto decideTypeUnions(const ast::Program& program, const ImportedInterfaces* imported) -> void {
    UnionPass(program, imported).walk(program.items, {});
}

} // namespace kex::semantic
