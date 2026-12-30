#include "constructors.hxx"

#include "../common/mangle.hxx"

#include <algorithm>
#include <iterator>
#include <utility>

namespace kex::semantic {

auto ConstructorTable::clear() -> void {
    m_byName.clear();
    m_all.clear();
}

auto ConstructorTable::add(Constructor constructor) -> Constructor& {
    auto& entries = m_byName[constructor.name];
    if (const auto known = std::ranges::find(entries, constructor.adt, &Constructor::adt);
        known != entries.end()) {
        if (constructor.declaredHere || !(*known)->declaredHere) {
            **known = std::move(constructor);
        }
        return **known;
    }
    return *entries.emplace_back(&m_all.emplace_back(std::move(constructor)));
}

auto ConstructorTable::named(const std::string& name) const -> const std::vector<Constructor*>& {
    static const std::vector<Constructor*> none;
    const auto found = m_byName.find(name);
    return found == m_byName.end() ? none : found->second;
}

auto ConstructorTable::ofType(const std::string& adt, const std::string& name) const
    -> const Constructor* {
    const auto& entries = named(name);
    const auto found = std::ranges::find(entries, adt, &Constructor::adt);
    return found == entries.end() ? nullptr : *found;
}

auto ConstructorTable::inModule(const std::string& module, const std::string& name) const
    -> const Constructor* {
    // This program may declare a module of a library module's name (a
    // manifest's `Net`): its own is meant.
    const Constructor* found = nullptr;
    for (const auto* one : named(name)) {
        if (one->module == module && (!found || (one->declaredHere && !found->declaredHere))) {
            found = one;
        }
    }
    return found;
}

auto ConstructorTable::resolve(
    const std::string& name, const ConstructorScope& scope, std::optional<std::size_t> values) const
    -> ResolvedConstructor {
    const auto& entries = named(name);
    ResolvedConstructor result;
    const auto decidedBy = [&](const auto& ofThisRank) {
        std::ranges::copy_if(entries, std::back_inserter(result.candidates), ofThisRank);
        if (result.candidates.empty()) {
            return false;
        }
        if (result.candidates.size() == 1) {
            result.constructor = result.candidates.front();
        } else if (values) {
            const auto takes = [&](const Constructor* one) { return one->arity == *values; };
            if (std::ranges::count_if(result.candidates, takes) == 1) {
                result.constructor = *std::ranges::find_if(result.candidates, takes);
            }
        }
        return true;
    };

    for (auto module = scope.module; !module.empty(); module = kex::mangle::scopeOf(module)) {
        if (decidedBy([&](const Constructor* one) { return one->module == module; })) {
            return result;
        }
    }
    if (decidedBy(
            [](const Constructor* one) { return one->module.empty() && one->declaredHere; }) ||
        decidedBy([&](const Constructor* one) {
            return !one->module.empty() && scope.imported && scope.imported(*one);
        })) {
        return result;
    }
    if (!decidedBy([](const Constructor* one) { return one->module.empty(); })) {
        decidedBy([](const Constructor* one) { return one->automatic; });
    }
    return result;
}

} // namespace kex::semantic
