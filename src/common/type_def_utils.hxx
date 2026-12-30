#pragma once

#include "../ast/ast.hxx"
#include <algorithm>
#include <optional>
#include <set>
#include <unordered_map>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

namespace kex {

struct TypeConstructorInfo {
    std::string name;
    size_t arity = 0;
};

// A single bare type name is the language's existing transparent-alias form
// (`type FilePath = String`). Keep this classification in one place so module
// exports, semantic interfaces, the interpreter, and BEAM lowering agree.
//
// A leading `|` opts out: `type SafeDivError = | DivideByZero` declares a
// one-variant ADT with a nullary constructor. That marker is the only thing
// separating the two readings, since both are a single capitalized name.
// An applied generic is one too: `type Incoming = Request<Binary>` renames a
// type, where `type Wrapped = Wrap(Binary)` declares a constructor.
inline auto isTransparentTypeAlias(const ast::TypeDef& def) -> bool {
    if (def.isDistinct || def.leadingPipe || !def.variants || def.variants->size() != 1 ||
        !(*def.variants)[0]) {
        return false;
    }
    const auto& only = (*def.variants)[0]->kind;
    if (std::holds_alternative<ast::TypeName>(only)) {
        return true;
    }
    const auto* generic = std::get_if<ast::GenericType>(&only);
    return generic && generic->applied;
}

// A union of types rather than a sum type: a variant not shaped as a
// constructor (`[Value]`, `{String: Value}`, `Web.Flat`) makes every bare
// name in it a type too (`type Value = String | Integer | Null | [Value]`).
// So does a declaration whose names are all types (`type Key = Integer |
// String`), which only resolving them tells: ast::TypeDef::namesTypes.
inline auto isTypeUnion(const ast::TypeDef& def) -> bool {
    if (def.isDistinct || !def.variants || def.variants->size() < 2) {
        return false;
    }
    if (def.namesTypes) {
        return true;
    }
    return std::any_of(def.variants->begin(), def.variants->end(), [](const auto& variant) {
        if (!variant) {
            return false;
        }
        if (const auto* name = std::get_if<ast::TypeName>(&variant->kind)) {
            return name->parts.size() != 1;
        }
        if (const auto* generic = std::get_if<ast::GenericType>(&variant->kind)) {
            return generic->name.parts.size() != 1;
        }
        return true;
    });
}

// What a non-generic alias stands for: a transparent alias's named type, a
// structural right-hand side (`type Nick = String?`, `type Handler = Env ->
// String`) no value carries as a tag, or the backing type of a distinct type
// (`distinct type UserId = String`), which is erased at run time. Null for a
// sum type and a generic alias or distinct type. `Type.fields` reads a field
// declared with one as what it stands for (kexhq/kex#530), on either backend.
inline auto aliasTarget(const ast::TypeDef& def) -> const ast::TypeExpr* {
    if (def.leadingPipe || !def.variants || def.variants->size() != 1 || !(*def.variants)[0] ||
        !def.typeParams.empty()) {
        return nullptr;
    }
    const auto* only = (*def.variants)[0].get();
    if (def.isDistinct || isTransparentTypeAlias(def)) {
        return only;
    }
    if (std::holds_alternative<ast::TypeName>(only->kind) ||
        std::holds_alternative<ast::GenericType>(only->kind)) {
        return nullptr;
    }
    return only;
}

// A trait's identity, the rule records follow: its own name at the top level,
// `Shop.Rules.Pricing` when `module Shop.Rules` declares it. Two modules may
// then each declare a `Shape` without one replacing the other.
inline auto traitIdentity(const std::string& modulePath, const std::string& name) -> std::string {
    return modulePath.empty() ? name : modulePath + "." + name;
}

// The identity a trait reference written in `scope` (a module path, "" at
// the top level) names, given the identities `known` accepts and `eachKnown`
// lists. In order: a trait of the innermost enclosing module outward
// (`Shape` inside `module Geo` is `Geo.Shape`; `Inner.Shape` inside `module
// Outer` may be `Outer.Inner.Shape`), one a `using` brought in, one declared
// as written, and last a trait exactly one module declares under that
// name — the way an unimported record is found. When several modules do,
// the reference is ambiguous: it comes back as written, unknown, and their
// identities land in `ambiguous` for the error to list.
template <typename Known, typename EachKnown>
auto resolveTraitName(
    const std::string& written,
    const std::string& scope,
    const std::vector<std::string>& imported,
    const Known& known,
    const EachKnown& eachKnown,
    std::vector<std::string>* ambiguous = nullptr) -> std::string {
    for (auto enclosing = scope; !enclosing.empty();) {
        if (const auto candidate = enclosing + "." + written; known(candidate)) {
            return candidate;
        }
        const auto dot = enclosing.rfind('.');
        if (dot == std::string::npos) {
            break;
        }
        enclosing.resize(dot);
    }
    for (const auto& module : imported) {
        if (const auto candidate = module + "." + written; known(candidate)) {
            return candidate;
        }
    }
    if (known(written)) {
        return written;
    }
    std::vector<std::string> matches;
    const auto suffix = "." + written;
    eachKnown([&](const std::string& identity) {
        if (identity.size() > suffix.size() && identity.ends_with(suffix)) {
            matches.push_back(identity);
        }
    });
    if (matches.size() == 1) {
        return matches.front();
    }
    if (ambiguous) {
        std::sort(matches.begin(), matches.end());
        *ambiguous = std::move(matches);
    }
    return written;
}

// The modules each scope's own `using` lines bring in, by module path (""
// for the file). Read from the declarations rather than tracked during a walk,
// for a phase that resolves names before it has walked to them.
template <typename Items>
auto collectScopeUsings(
    const Items& items,
    std::unordered_map<std::string, std::set<std::string>>& out,
    const std::string& modulePath = "") -> void {
    for (const auto& item : items) {
        if (auto* block = std::get_if<std::unique_ptr<ast::UsingBlock>>(&item);
            block && *block && (*block)->body.empty()) {
            std::string module = (*block)->module.dotted();
            out[modulePath].insert(std::move(module));
        } else if (auto* nested = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item);
                   nested && *nested) {
            const auto& name = (*nested)->name;
            const bool qualified = !modulePath.empty() && name.rfind(modulePath + ".", 0) == 0;
            collectScopeUsings(
                (*nested)->body, out,
                modulePath.empty() || qualified ? name : modulePath + "." + name);
        }
    }
}

// What `using`s are in effect in `scope`: the file's, and every enclosing
// module's own.
inline auto usingsVisibleIn(
    const std::unordered_map<std::string, std::set<std::string>>& scopeUsings,
    const std::string& scope) -> std::set<std::string> {
    std::set<std::string> visible;
    auto add = [&](const std::string& path) {
        if (auto found = scopeUsings.find(path); found != scopeUsings.end()) {
            visible.insert(found->second.begin(), found->second.end());
        }
    };
    add("");
    for (auto enclosing = scope; !enclosing.empty();) {
        add(enclosing);
        const auto dot = enclosing.rfind('.');
        if (dot == std::string::npos) {
            break;
        }
        enclosing.resize(dot);
    }
    return visible;
}

// Every `trait` a program declares, at the top level or inside any module,
// with the path of the module declaring it ("" at the top level). Every phase
// that keeps a trait table walks it this way, so one declared inside a module
// is not known to the checker yet missing from the runtime.
template <typename Items, typename Visit>
auto forEachTraitDef(const Items& items, const Visit& visit, const std::string& modulePath = "")
    -> void {
    for (const auto& item : items) {
        if (auto* trait = std::get_if<std::unique_ptr<ast::TraitDef>>(&item); trait && *trait) {
            visit(**trait, modulePath);
        } else if (auto* module = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item);
                   module && *module) {
            // A nested module may be written already qualified by its parent.
            const auto& name = (*module)->name;
            const bool qualified = !modulePath.empty() && name.rfind(modulePath + ".", 0) == 0;
            forEachTraitDef(
                (*module)->body, visit,
                modulePath.empty() || qualified ? name : modulePath + "." + name);
        }
    }
}

// Every `type` a program declares, at the top level, inside any module, or
// in a visibility block, with the path of the module declaring it.
template <typename Items, typename Visit>
auto forEachTypeDef(const Items& items, const Visit& visit, const std::string& modulePath = "")
    -> void {
    for (const auto& item : items) {
        std::visit(
            [&](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeDef>>) {
                    if (node) {
                        visit(*node, modulePath);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                    if (node) {
                        forEachTypeDef(node->items, visit, modulePath);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    if (!node) {
                        return;
                    }
                    const auto& name = node->name;
                    const bool qualified =
                        !modulePath.empty() && name.rfind(modulePath + ".", 0) == 0;
                    forEachTypeDef(
                        node->body, visit,
                        modulePath.empty() || qualified ? name : modulePath + "." + name);
                }
            },
            item);
    }
}

// The dispatch names a `make` target covers. Normally one, but a union target
// (`make Float | Integer do ... end`) applies the block to every member, so
// each gets its own registration under the same function names. Nested unions
// flatten. Returns names in source order, deduplicated; an unnameable member
// (a bare generic, say) is skipped rather than poisoning the whole list.
// The type names a module DECLARES (records, ADTs/aliases), directly or in a
// nested module. A `make` targeting one of these is part of that type's own
// interface — it travels with any value of the type, so it is not import-gated.
// A `make` targeting anything else is patching a FOREIGN type, which is the
// action-at-a-distance `using` has to gate (spec/module_scoped_make.kex).
template <typename Items>
inline auto collectDeclaredTypeNames(const Items& items, std::set<std::string>& out) -> void {
    for (const auto& item : items) {
        std::visit(
            [&out](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::RecordDef>>) {
                    if (node) {
                        out.insert(node->name);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeDef>>) {
                    if (node) {
                        out.insert(node->name);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    if (node) {
                        collectDeclaredTypeNames(node->body, out);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::CompiledBlock>>) {
                    // `compiled do … end` declares into the surrounding scope.
                    if (node) {
                        collectDeclaredTypeNames(node->items, out);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                    if (node) {
                        collectDeclaredTypeNames(node->items, out);
                    }
                }
            },
            item);
    }
}

// Every trait name the program declares, nested modules and visibility
// blocks included: a trait is a type annotations may name.
template <typename Items>
inline auto collectDeclaredTraitNames(const Items& items, std::set<std::string>& out) -> void {
    for (const auto& item : items) {
        std::visit(
            [&out](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::TraitDef>>) {
                    if (node) {
                        out.insert(node->name);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    if (node) {
                        collectDeclaredTraitNames(node->body, out);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::CompiledBlock>>) {
                    if (node) {
                        collectDeclaredTraitNames(node->items, out);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                    if (node) {
                        collectDeclaredTraitNames(node->items, out);
                    }
                }
            },
            item);
    }
}

template <typename Items>
inline auto collectDeclaredRecordNames(const Items& items, std::set<std::string>& out) -> void {
    for (const auto& item : items) {
        std::visit(
            [&out](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::RecordDef>>) {
                    if (node) {
                        out.insert(node->name);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::CompiledBlock>>) {
                    if (node) {
                        collectDeclaredRecordNames(node->items, out);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                    if (node) {
                        collectDeclaredRecordNames(node->items, out);
                    }
                }
            },
            item);
    }
}

// The records `items`' nested modules declare, by their path from the module
// that holds `items`: `TCP.TCPConnection` for `module TCP do record
// TCPConnection` inside `Net.Socket`. A `make TCP.TCPConnection` written
// there names that record; read by its spelling alone it named a type no
// module declares, so its functions went to no receiver, and a call took
// another type's function of the same name instead (kexhq/kex#620).
// `module` is the path of the module holding `items`, `path` the one being
// walked; a nested module's name may already be its whole path.
template <typename Items>
inline auto collectNestedRecordPaths(
    const Items& items,
    std::set<std::string>& out,
    const std::string& module,
    const std::string& path = "") -> void {
    const auto& current = path.empty() ? module : path;
    for (const auto& item : items) {
        std::visit(
            [&](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    if (node) {
                        collectNestedRecordPaths(
                            node->body, out, module, ast::nestedModulePath(current, node->name));
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::RecordDef>>) {
                    if (node && current != module) {
                        const auto relative =
                            module.empty() ? current : current.substr(module.size() + 1);
                        out.insert(relative + "." + node->name);
                    }
                } else if constexpr (
                    std::is_same_v<T, std::unique_ptr<ast::CompiledBlock>> ||
                    std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                    if (node) {
                        collectNestedRecordPaths(node->items, out, module, current);
                    }
                }
            },
            item);
    }
}

// Whether a `make` block's structural target (`make [T]`, `make {K: V}`)
// counts as the named `List` / `Map` for a caller.
enum class StructuralTarget { Excluded, Named };

// The name a `make` block's target is written with: the parts of `Box` for
// `make Box` and `make Box<T>`, and with StructuralTarget::Named, `List` for
// `make [T]` and `Map` for `make {K: V}`. nullopt for any other target. Each
// caller then takes what it needs — the dotted spelling, the last segment —
// instead of re-deriving the name from the target's kinds.
inline auto writtenMakeTarget(
    const ast::TypeExprPtr& target, StructuralTarget structural = StructuralTarget::Named)
    -> std::optional<ast::TypeName> {
    if (!target) {
        return std::nullopt;
    }
    if (const auto* name = std::get_if<ast::TypeName>(&target->kind)) {
        return name->parts.empty() ? std::nullopt : std::optional(*name);
    }
    if (const auto* generic = std::get_if<ast::GenericType>(&target->kind)) {
        return generic->name.parts.empty() ? std::nullopt : std::optional(generic->name);
    }
    if (structural == StructuralTarget::Named) {
        if (std::holds_alternative<ast::ListType>(target->kind)) {
            return ast::TypeName{{"List"}};
        }
        if (std::holds_alternative<ast::MapType>(target->kind)) {
            return ast::TypeName{{"Map"}};
        }
    }
    return std::nullopt;
}

// The last segment of that name ("" when there is none): the type a make
// block extends, as the receiver tables key it.
inline auto makeTargetLeaf(const ast::TypeExprPtr& target) -> std::string {
    const auto name = writtenMakeTarget(target);
    return name ? name->parts.back() : std::string{};
}

inline auto makeTargetNames(
    const ast::TypeExprPtr& target,
    const std::string& module = "",
    const std::set<std::string>& records = {}) -> std::vector<std::string> {
    std::vector<std::string> names;
    auto add = [&names, &module, &records](std::string n) {
        if (n.empty()) {
            return;
        }
        if (!module.empty() && records.count(n)) {
            n = module + "." + n;
        }
        if (std::find(names.begin(), names.end(), n) == names.end()) {
            names.push_back(std::move(n));
        }
    };
    auto walk = [&](auto&& self, const ast::TypeExprPtr& t) -> void {
        if (!t) {
            return;
        }
        if (const auto* un = std::get_if<ast::UnionType>(&t->kind)) {
            self(self, un->left);
            self(self, un->right);
            return;
        }
        if (const auto* tn = std::get_if<ast::TypeName>(&t->kind)) {
            std::string name = kex::join(tn->parts, ".");
            add(std::move(name));
            return;
        }
        if (const auto* gt = std::get_if<ast::GenericType>(&t->kind)) {
            std::string name = gt->name.dotted();
            add(std::move(name));
            return;
        }
        if (std::holds_alternative<ast::ListType>(t->kind)) {
            add("List");
            return;
        }
        if (std::holds_alternative<ast::MapType>(t->kind)) {
            add("Map");
            return;
        }
    };
    walk(walk, target);
    return names;
}

// Every type a `make` block targets, nested modules and visibility blocks
// included: `make Box do` makes `Box` a type annotations may name.
template <typename Items>
inline auto collectMakeTargetNames(const Items& items, std::set<std::string>& out) -> void {
    for (const auto& item : items) {
        std::visit(
            [&out](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::MakeDef>>) {
                    if (node) {
                        for (const auto& name : makeTargetNames(node->target)) {
                            out.insert(name);
                        }
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    if (node) {
                        collectMakeTargetNames(node->body, out);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::CompiledBlock>>) {
                    if (node) {
                        collectMakeTargetNames(node->items, out);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                    if (node) {
                        collectMakeTargetNames(node->items, out);
                    }
                }
            },
            item);
    }
}

inline auto typeConstructors(const ast::TypeDef& def)
    -> std::optional<std::vector<TypeConstructorInfo>> {
    if (!def.variants || def.isDistinct || isTransparentTypeAlias(def)) {
        return std::vector<TypeConstructorInfo>{};
    }
    if (isTypeUnion(def)) {
        return std::nullopt;
    }

    std::vector<TypeConstructorInfo> result;
    for (const auto& variant : *def.variants) {
        if (!variant) {
            return std::nullopt;
        }
        if (const auto* plain = std::get_if<ast::TypeName>(&variant->kind);
            plain && plain->parts.size() == 1) {
            result.push_back({plain->parts.front(), 0});
            continue;
        }
        if (const auto* generic = std::get_if<ast::GenericType>(&variant->kind);
            generic && generic->name.parts.size() == 1) {
            result.push_back({generic->name.parts.front(), generic->args.size()});
            continue;
        }
        return std::nullopt;
    }
    return result;
}

} // namespace kex
