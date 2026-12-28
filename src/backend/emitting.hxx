#pragma once
// What the emitters of the whole-program backends share. Each writes every node
// and every operation of the IR by name, with no case for the rest, so that a
// new one does not compile until each backend says what it does with it.
#include "backend.hxx"
#include "names.hxx"

#include "../ir/walk.hxx"

#include <concepts>
#include <cstdlib>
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
concept Unsupported = OneOf<Node, ir::TryThrow, ir::TryCatch, ir::Receive>;

inline auto described(const ir::TryThrow&) -> std::string {
    return "`.try` or `rescue`";
}
inline auto described(const ir::TryCatch&) -> std::string {
    return "`.try` or `rescue`";
}
inline auto described(const ir::Receive&) -> std::string {
    return "`receive`";
}

// What the output calls the IR's `name`.
template <typename Value>
auto nameOf(const ir::Var& variable, const Names<Value>& names, const std::string& target)
    -> Value {
    const auto* name = names.find(variable.name);
    if (!name) {
        unsupported("the name `" + variable.name + "` here", target);
    }
    return *name;
}

// Whether a value of this type is kept bare, as the machine's own number. Every
// other says what it is, whatever its type.
inline auto isBare(const ir::Type& type) -> bool {
    return type.kind == ir::Type::Kind::Float;
}

// A Float's literal, read as the program is.
inline auto floatOf(const std::string& text) -> double {
    return std::strtod(text.c_str(), nullptr);
}

// The name `e` only converts, and keeps as it is, or null: `let n = narrow(n)`.
inline auto convertedName(const ir::Expr& e) -> const ir::Var* {
    const auto* converted = std::get_if<ir::Convert>(&e.node);
    return converted && !isBare(converted->from) && !isBare(converted->to)
               ? std::get_if<ir::Var>(&converted->value->node)
               : nullptr;
}

// A local function is a loop, or what several ways through a match go on with.
// Each call of one is the last thing its place does, so none is a function in
// the output: its body stands where it is entered, and a call from inside it
// goes back to the start. Entered at one place, that is where the call is;
// entered at more, after all of them.
inline auto calls(const ir::Call& call, const ir::LetRec& local) -> bool {
    return call.module.empty() && call.name == local.name &&
           call.args.size() == local.params.size();
}

// How many calls enter `local` from outside.
inline auto entriesOf(const ir::LetRec& local) -> std::size_t {
    std::size_t count = 0;
    const auto look = [&](const auto& self, const ir::Expr& e) -> void {
        if (const auto* call = std::get_if<ir::Call>(&e.node); call && calls(*call, local)) {
            ++count;
        }
        // One of the same name inside hides it.
        if (const auto* other = std::get_if<ir::LetRec>(&e.node);
            other && other->name == local.name && other->params.size() == local.params.size()) {
            return;
        }
        ir::forEachChild(e, [&](const ir::ExprPtr& child) {
            if (child) {
                self(self, *child);
            }
        });
    };
    look(look, *local.contBody);
    return count;
}

[[noreturn]] inline auto unsupportedCall(const std::string& target) -> void {
    unsupported("a loop entered from a block, or in the middle of itself", target);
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
