#pragma once
// What the emitters of the whole-program backends share. Each writes every node
// and every operation of the IR by name, with no case for the rest, so that a
// new one does not compile until each backend says what it does with it.
#include "backend.hxx"
#include "names.hxx"

#include <concepts>
#include <optional>
#include <string>
#include <vector>

namespace kex::backend {

// Each in its emitter's file; backendFor has them.
auto javaScriptBackend() -> const Backend&;
auto nativeBackend() -> const Backend&;

template <typename Node, typename... Nodes>
concept OneOf = (std::same_as<Node, Nodes> || ...);

// Nodes no backend here compiles yet, as a message calls them.
template <typename Node>
concept Unsupported = OneOf<Node, ir::TryThrow, ir::TryCatch, ir::LetRec, ir::Receive>;

inline auto described(const ir::TryThrow&) -> std::string {
    return "`.try` or `rescue`";
}
inline auto described(const ir::TryCatch&) -> std::string {
    return "`.try` or `rescue`";
}
inline auto described(const ir::LetRec&) -> std::string {
    return "a loop";
}
inline auto described(const ir::Receive&) -> std::string {
    return "`receive`";
}

// What the output calls the IR's `name`.
inline auto nameOf(const ir::Var& variable, const Names& names, const std::string& target)
    -> std::string {
    const auto* name = names.find(variable.name);
    if (!name) {
        unsupported("the name `" + variable.name + "` here", target);
    }
    return *name;
}

// The name `e` only converts, or null: `let n = narrow(n)`.
inline auto convertedName(const ir::Expr& e) -> const ir::Var* {
    const auto* converted = std::get_if<ir::Convert>(&e.node);
    return converted ? std::get_if<ir::Var>(&converted->value->node) : nullptr;
}

// One way through a function's clauses or a match's.
struct Clause {
    const std::vector<ir::PatternPtr>* patterns;
    const std::optional<ir::ExprPtr>* guard;
    const ir::ExprPtr* body;
};

inline auto clausesOf(const ir::FunDef& function) -> std::vector<Clause> {
    std::vector<Clause> out;
    for (const auto& clause : function.clauses) {
        out.push_back({&clause.params, &clause.guard, &clause.body});
    }
    return out;
}

inline auto clausesOf(const ir::Match& match) -> std::vector<Clause> {
    std::vector<Clause> out;
    for (const auto& clause : match.clauses) {
        out.push_back({&clause.patterns, &clause.guard, &clause.body});
    }
    return out;
}

} // namespace kex::backend
