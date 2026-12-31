#include "make_value_test.hxx"

#include "../common/well_known.hxx"

#include <map>
#include <memory>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace kex::semantic {

namespace {

// `open` holds the aliases and distinct types being tested around this one, by
// their type as printed, each with whether it was met again inside.
auto testOf(
    const TypePtr& type, const ValueTestQuestions& checker, std::map<std::string, bool>& open)
    -> ValueTestPtr {
    const auto made = [](ValueTest test) { return std::make_shared<const ValueTest>(test); };
    const auto named = [&](std::string name) {
        return made({.kind = ValueTestKind::Named, .name = std::move(name)});
    };
    if (!type) {
        return made({});
    }
    const auto all = [&](ValueTestKind kind, const std::vector<TypePtr>& types) {
        ValueTest test{.kind = kind};
        for (const auto& member : types) {
            test.members.push_back(testOf(member, checker, open));
        }
        return made(std::move(test));
    };
    // `Number` and `Float` are the language's own, carried as constraints; a
    // declared trait any type may implement.
    if (const auto* constrained = std::get_if<ConstrainedType>(&type->kind);
        constrained && isPrimitiveTypeName(constrained->traitName)) {
        return named(constrained->traitName);
    }
    if (checker.isTrait(type)) {
        return made({});
    }
    // An alias and a distinct type are what stands behind them.
    if (std::holds_alternative<NamedType>(type->kind)) {
        if (const auto behind = checker.behind(type); behind && !typesEqual(behind, type)) {
            const auto key = typeToString(type);
            if (const auto around = open.find(key); around != open.end()) {
                around->second = true;
                return made({.kind = ValueTestKind::Again, .name = key});
            }
            open.emplace(key, false);
            auto test = testOf(behind, checker, open);
            const bool again = open.at(key);
            open.erase(key);
            if (!again) {
                return test;
            }
            auto labelled = *test;
            labelled.label = key;
            return made(std::move(labelled));
        }
    }
    return std::visit(
        [&](const auto& kind) -> ValueTestPtr {
            using T = std::decay_t<decltype(kind)>;
            if constexpr (std::is_same_v<T, PrimitiveType>) {
                return named(std::string(primitiveKindName(kind.kind)));
            } else if constexpr (std::is_same_v<T, SizedIntType>) {
                return made(
                    {.kind = ValueTestKind::SizedInteger,
                     .bits = kind.bits,
                     .isSigned = kind.isSigned});
            } else if constexpr (std::is_same_v<T, SizedFloatType>) {
                return named(kex::names::kFloatType);
            } else if constexpr (std::is_same_v<T, NamedType>) {
                return made(
                    {.kind = ValueTestKind::Named,
                     .name = kind.name,
                     .inModule = checker.inModule(kind.name),
                     .settled = checker.settled(kind.name)});
            } else if constexpr (std::is_same_v<T, ListType>) {
                return all(ValueTestKind::List, {kind.element});
            } else if constexpr (std::is_same_v<T, MapType>) {
                return all(ValueTestKind::Map, {kind.key, kind.value});
            } else if constexpr (std::is_same_v<T, TupleType>) {
                return all(ValueTestKind::Tuple, kind.elements);
            } else if constexpr (std::is_same_v<T, OptionalType>) {
                return all(ValueTestKind::Optional, {kind.inner});
            } else if constexpr (std::is_same_v<T, RecordType>) {
                ValueTest test{.kind = ValueTestKind::Record};
                for (const auto& [name, field] : kind.fields) {
                    test.fields.push_back(name);
                    test.members.push_back(testOf(field, checker, open));
                }
                return made(std::move(test));
            } else if constexpr (std::is_same_v<T, UnionType>) {
                return all(ValueTestKind::Union, kind.members);
            } else if constexpr (std::is_same_v<T, IntersectionType>) {
                return all(ValueTestKind::Intersection, kind.members);
            } else if constexpr (std::is_same_v<T, FuncType>) {
                return made(
                    {.kind = ValueTestKind::Function,
                     .arity = static_cast<std::int64_t>(takenArguments(kind))});
            } else {
                return made({});
            }
        },
        type->kind);
}

} // namespace

auto makeValueTest(const TypePtr& type, const ValueTestQuestions& checker) -> ValueTestPtr {
    std::map<std::string, bool> open;
    return testOf(type, checker, open);
}

} // namespace kex::semantic
