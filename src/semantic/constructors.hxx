#pragma once

#include "imported_interfaces.hxx"
#include "types.hxx"

#include "../ast/ast.hxx"

#include <cstddef>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace kex::semantic {

// One constructor of one sum type, as declared. Two types may each declare an
// `On`: those are two entries, told apart by the type, never by the spelling.
struct Constructor {
    std::string name;
    // The identity of the sum type declaring it.
    std::string adt;
    // The module declaring that type, "" at the top level of a file.
    std::string module;
    std::size_t arity = 0;
    bool isPublic = true;
    // Of a module the prelude imports by itself.
    bool automatic = false;
    // The declaration, for a type of this program.
    const ast::TypeDef* declaration = nullptr;
    // Declared in this program, so `payloadExprs` holds every payload.
    bool declaredHere = false;
    std::size_t typeParamCount = 0;
    // `slots[i]` is the type parameter payload `i` is (`Just(X)`: 0), or -1
    // for a payload of another type.
    std::vector<int> slots;
    std::vector<TypePtr> payloadTypes;
    // The payloads as written: read again in the declaring module once every
    // type is known, since a sum type is registered before the records are.
    std::vector<const ast::TypeExpr*> payloadExprs;
    // The type's parameters as written: parameter `i` is the letter -(i + 1).
    std::vector<std::string> typeParams;
};

// What a bare constructor name can reach from one place.
struct ConstructorScope {
    // The module the name is written in, "" at the top level.
    std::string module;
    // Whether a `using` in force brings this constructor in bare.
    std::function<bool(const Constructor&)> imported;
};

struct ResolvedConstructor {
    // Null when nothing in scope has the name, or several of one rank do.
    const Constructor* constructor = nullptr;
    // Those of the first rank with any: two or more are ambiguous.
    std::vector<const Constructor*> candidates;
};

// Every constructor the program can name, and the one rule for what a name
// means. The first of these with any decides: the enclosing modules, innermost
// first; this program's top level; what a `using` brings in; the prelude; a
// module the prelude imports.
class ConstructorTable {
public:
    auto clear() -> void;
    // A type met twice, as an import and as a module of this program, is one
    // entry: the declaration in this program. The entry stays where it is:
    // pointers to it hold until clear().
    auto add(Constructor constructor) -> Constructor&;

    auto named(const std::string& name) const -> const std::vector<Constructor*>&;
    auto ofType(const std::string& adt, const std::string& name) const -> const Constructor*;
    auto inModule(const std::string& module, const std::string& name) const -> const Constructor*;

    // `values`: how many values it is given, where that is known. It picks
    // among several of one rank, never one of a later rank.
    auto resolve(
        const std::string& name,
        const ConstructorScope& scope,
        std::optional<std::size_t> values = std::nullopt) const -> ResolvedConstructor;

    auto all() -> std::deque<Constructor>& {
        return m_all;
    }
    auto all() const -> const std::deque<Constructor>& {
        return m_all;
    }

private:
    std::deque<Constructor> m_all;
    std::unordered_map<std::string, std::vector<Constructor*>> m_byName;
};

} // namespace kex::semantic
