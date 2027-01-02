// What a `make` block's bound says of its letter: the `A` of `make A is Costed => Box<A>`.
#include "typechecker.hxx"
#include "typechecker_call.hxx"
#include "typechecker_internal.hxx"
#include <functional>

namespace kex::semantic {

using namespace kex::semantic::detail;

auto TypeChecker::makeBoundOf(const TypePtr& letter, const std::string& function) const
    -> std::optional<std::string> {
    const auto id = typeVariableId(resolve(letter));
    if (!id || !m_currentMakeType) {
        return std::nullopt;
    }
    std::vector<TypePtr> arguments;
    forEachTypeChild(resolve(m_currentMakeType), [&](const TypePtr& argument) {
        arguments.push_back(argument);
    });
    for (const auto& [position, trait] : m_currentMakeBounds) {
        if (position < arguments.size() && typeVariableId(resolve(arguments[position])) == id &&
            (function.empty() || m_traits.hasFunction(trait, function))) {
            return trait;
        }
    }
    return std::nullopt;
}

// `@item.cost` in `make A is Costed => Box<A>` is a call on something Costed, as it is where a
// function bounds its `A`. What it gives of that type is an `A` again.
auto TypeChecker::typeOfBoundedReceiver(CallSite& site) -> std::optional<TypePtr> {
    if (!site.isDotCall || site.argTypes.empty()) {
        return std::nullopt;
    }
    const auto trait = makeBoundOf(site.argTypes.front(), site.name);
    if (!trait) {
        return std::nullopt;
    }
    const auto replaced = [&](const TypePtr& type, const TypePtr& from, const TypePtr& to) {
        const std::function<TypePtr(const TypePtr&)> replace = [&](const TypePtr& part) {
            const auto resolved = resolve(part);
            return typesEqual(resolved, from) ? to : mapTypeChildren(resolved, replace);
        };
        return replace(type);
    };
    const auto letter = resolve(site.argTypes.front());
    const auto bounded = Type::constrained(typeToString(letter), *trait);
    auto argTypes = site.argTypes;
    for (auto& argument : argTypes) {
        argument = replaced(argument, letter, bounded);
    }
    const auto result = checkCallCore(
        site.name, argTypes, site.loc, true, site.dotCall, site.callExpr, site.argumentExprs);
    return replaced(result, bounded, letter);
}

} // namespace kex::semantic
