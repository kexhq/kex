#include "function_groups.hxx"
#include "../common/well_known.hxx"
#include "type_text.hxx"

#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>

namespace kex::ast {

auto isValueBinding(const FunctionDef& fn) -> bool {
    return fn.clauses.size() == 1 && !fn.clauses[0].hasParamList && fn.clauses[0].params.empty() &&
           fn.clauses[0].body.size() == 1 && fn.clauses[0].body[0] != nullptr;
}

auto functionDispatchTypes(const FunctionClause& clause, const std::string& receiverType)
    -> std::vector<std::string> {
    std::vector<std::string> types{receiverType};
    for (const auto& param : clause.params) {
        types.push_back(
            param.type && *param.type ? typeText(**param.type, TypeSpelling::Dispatch) : "Any");
    }
    return types;
}

auto functionDispatchTypes(const FunctionDef& function, const std::string& receiverType)
    -> std::vector<std::string> {
    if (function.clauses.empty()) {
        return {receiverType};
    }
    return functionDispatchTypes(function.clauses.front(), receiverType);
}

// Splitting same-name functions into per-signature functions is only sound when
// the signatures actually SEPARATE the values they accept — that is what lets
// a call site pick one statically (`Date + Duration` vs `Date + Period`) and
// what makes the guard-based dispatchers exhaustive.
//
// A position left untyped renders as `Any` and claims every value there, so a
// set mixing `Any` with a concrete type in one position is not an overload set
// at all: it is ordinary clause dispatch that happens to be spelled as several
// `let`s, as in `make Ordering`'s
//
//   let combine(@Equal, other: Ordering) = other
//   let combine(@Less, _)                = Less
//
// Those must stay ONE function so the clauses keep their source order; split
// apart, the receiver dispatcher sees two impls for the same type and neither
// is reachable. Differing param counts are equally inseparable.
auto separableOverloadSignatures(const std::map<std::string, std::vector<std::string>>& signatures)
    -> bool {
    const auto width = signatures.begin()->second.size();
    for (const auto& [signature, types] : signatures) {
        (void)signature;
        if (types.size() != width) {
            return false;
        }
    }
    for (size_t i = 0; i < width; i++) {
        bool any = false, concrete = false;
        for (const auto& [signature, types] : signatures) {
            (void)signature;
            if (types[i] == "Any") {
                any = true;
            } else {
                concrete = true;
            }
        }
        if (any && concrete) {
            return false;
        }
    }
    return true;
}

auto takesReceiverPattern(const FunctionClause& clause) -> bool {
    if (clause.params.empty()) {
        return false;
    }
    const auto& first = clause.params[0];
    return !first.name && first.pattern && *first.pattern &&
           std::holds_alternative<ThisPattern>((*first.pattern)->kind);
}

auto makeFunctionArity(const FunctionClause& clause) -> size_t {
    // Implicit `this` only (`let reverse = …`), or before the parameters.
    return takesReceiverPattern(clause) ? clause.params.size() : clause.params.size() + 1;
}

auto makeFunctionArity(const FunctionDef& function) -> size_t {
    if (function.clauses.empty()) {
        return 1;
    }
    return makeFunctionArity(function.clauses.front());
}

// A free function never gets an implicit receiver slot, so `makeFunctionArity`'s
// "an unnamed first pattern is the receiver" reading is wrong for it: it made
// `respond(reply: String, route: String)` and `respond(JSON { status, body },
// route: String)` look like functions of different arity (kexhq/kex#347).
auto freeFunctionArity(const FunctionDef& function) -> size_t {
    if (function.clauses.empty()) {
        return 0;
    }
    return function.clauses.front().params.size();
}

namespace {

// What a value of `type` looks like at run time, as far as a test on the value
// can see: the type's name, or the shape of a list, map, optional, tuple or
// function. Empty for a type it says nothing certain about (a union, a type
// variable).
auto runtimeShape(const TypeExpr& type) -> std::string {
    return std::visit(
        [](const auto& node) -> std::string {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, TypeName>) {
                return node.dotted();
            } else if constexpr (std::is_same_v<T, GenericType>) {
                return node.name.dotted();
            } else if constexpr (std::is_same_v<T, ListType>) {
                return "[]";
            } else if constexpr (std::is_same_v<T, MapType>) {
                return "{}";
            } else if constexpr (std::is_same_v<T, OptionalType>) {
                return "?";
            } else if constexpr (std::is_same_v<T, TupleType>) {
                return "(" + std::to_string(node.elements.size()) + ")";
            } else if constexpr (std::is_same_v<T, FunctionType> || std::is_same_v<T, BlockType>) {
                return "->";
            }

            return {};
        },
        type.kind);
}

auto declaredType(const Param& param) -> const TypeExpr* {
    if (param.type && *param.type) {
        return param.type->get();
    }

    return param.signatureType;
}

// The clause's signature as written, by which clauses of one overload are
// grouped: its parameter types, in dispatch spelling.
auto writtenSignature(const FunctionClause& clause) -> std::string {
    std::string key;
    for (const auto& param : clause.params) {
        const auto* declared = declaredType(param);
        key += declared ? typeText(*declared, TypeSpelling::Dispatch) : "_";
        key += ",";
    }

    return key;
}

} // namespace

auto inseparableOverloads(
    const FunctionDef& function, const std::function<bool(const Param&)>& takesTrait)
    -> std::vector<std::vector<const FunctionClause*>> {
    const auto signatures = signatureClauses(function);
    const auto inseparable = [](const FunctionClause& left, const FunctionClause& right) {
        if (left.params.size() != right.params.size() || left.params.empty() ||
            writtenSignature(left) == writtenSignature(right)) {
            return false;
        }
        for (std::size_t i = 0; i < left.params.size(); ++i) {
            const auto* leftType = declaredType(left.params[i]);
            const auto* rightType = declaredType(right.params[i]);
            if (!leftType || !rightType) {
                return false;
            }
            const auto shape = runtimeShape(*leftType);
            if (shape.empty() || shape != runtimeShape(*rightType)) {
                return false;
            }
        }
        return true;
    };
    bool any = signatures.size() > 1 && std::ranges::any_of(signatures, [&](const auto* clause) {
                   return std::ranges::any_of(clause->params, takesTrait);
               });
    for (std::size_t i = 0; i < signatures.size() && !any; ++i) {
        for (std::size_t j = i + 1; j < signatures.size() && !any; ++j) {
            any = inseparable(*signatures[i], *signatures[j]);
        }
    }
    if (!any) {
        return {};
    }
    std::vector<std::vector<const FunctionClause*>> overloads;
    for (const auto* signature : signatures) {
        const auto key = writtenSignature(*signature);
        auto& clauses = overloads.emplace_back();
        for (const auto& clause : function.clauses) {
            const bool untyped = std::ranges::none_of(
                clause.params, [](const Param& param) { return declaredType(param) != nullptr; });
            const bool ownCase = untyped && clause.params.size() == signature->params.size();
            if (writtenSignature(clause) == key || ownCase) {
                clauses.push_back(&clause);
            }
        }
    }

    return overloads;
}

auto signatureClauses(const FunctionDef& function) -> std::vector<const FunctionClause*> {
    const auto declaresTypes = [](const FunctionClause& clause) {
        return (clause.returnAnnotation && *clause.returnAnnotation) ||
               std::ranges::any_of(clause.params, [](const Param& param) {
                   return (param.type && *param.type) || param.signatureType;
               });
    };
    std::vector<const FunctionClause*> out;
    std::set<std::string> seen;
    for (const auto& clause : function.clauses) {
        // A clause that declares no types (`repeat(0)` beside `repeat(n:
        // Integer) -> This`) is a case of a typed sibling's signature, not a
        // signature of its own: counted apart, the two read as an overload
        // no call could choose between.
        if (!declaresTypes(clause) &&
            std::ranges::any_of(function.clauses, [&](const FunctionClause& sibling) {
                return &sibling != &clause && declaresTypes(sibling) &&
                       sibling.params.size() == clause.params.size();
            })) {
            continue;
        }
        std::string key;
        for (const auto& param : clause.params) {
            if (param.type && *param.type) {
                key += typeText(**param.type, TypeSpelling::Dispatch);
            } else if (param.signatureType) {
                key += typeText(*param.signatureType, TypeSpelling::Dispatch);
            } else {
                key += "_";
            }
            key += ",";
        }
        key += "->";
        if (clause.returnAnnotation && *clause.returnAnnotation) {
            key += typeText(**clause.returnAnnotation, TypeSpelling::Dispatch);
        }
        if (seen.insert(std::move(key)).second) {
            out.push_back(&clause);
        }
    }
    return out;
}

auto parameterNames(const FunctionDef& function) -> std::vector<std::string> {
    std::vector<std::string> names;
    for (const auto& clause : function.clauses) {
        if (names.size() < clause.params.size()) {
            names.resize(clause.params.size());
        }
        for (size_t i = 0; i < clause.params.size(); ++i) {
            if (names[i].empty() && clause.params[i].name) {
                names[i] = *clause.params[i].name;
            }
        }
    }
    return names;
}

auto parameterDefaults(const FunctionDef& function) -> std::vector<const ExprPtr*> {
    std::vector<const ExprPtr*> defaults;
    for (const auto& clause : function.clauses) {
        if (defaults.size() < clause.params.size()) {
            defaults.resize(clause.params.size(), nullptr);
        }
        for (size_t i = 0; i < clause.params.size(); ++i) {
            if (!defaults[i] && clause.params[i].defaultValue) {
                defaults[i] = &*clause.params[i].defaultValue;
            }
        }
    }
    return defaults;
}

namespace {

using OverloadKey = std::pair<std::string, size_t>;

// Where a container sits decides how its declarations' arity is counted and
// whether argument-type overloads can split a name.
struct GroupContext {
    bool functions = false;
    // For a make block: the (name, arity) pairs that are argument-type
    // overload sets, whose declarations group by dispatch types.
    std::set<OverloadKey> overloaded;
};

auto arityIn(const GroupContext& context, const FunctionDef& function) -> size_t {
    return context.functions ? makeFunctionArity(function) : freeFunctionArity(function);
}

auto continuesGroup(const GroupContext& context, const FunctionDef& open, const FunctionDef& next)
    -> bool {
    if (open.name != next.name) {
        return false;
    }
    // `let %{expr}(...)` computes its name at compile time; two of these are
    // never the same declaration even when they happen to share `name == "%"`.
    if (open.computedName || next.computedName) {
        return false;
    }
    // Left apart so the checker can say the purity disagrees, rather than
    // the whole function silently taking the first declaration's.
    if (open.isFoul != next.isFoul || open.isSlot != next.isSlot || open.isAsync != next.isAsync ||
        open.hook != next.hook || open.isPredicate != next.isPredicate) {
        return false;
    }
    if (open.clauses.empty() || next.clauses.empty()) {
        return false;
    }
    const auto arity = arityIn(context, open);
    if (arity != arityIn(context, next)) {
        return false;
    }
    if (context.functions && context.overloaded.count({open.name, arity})) {
        return functionDispatchTypes(open, "") == functionDispatchTypes(next, "");
    }
    return true;
}

template <typename Item>
auto functionIn(Item& item) -> FunctionDef* {
    if (auto* function = std::get_if<std::unique_ptr<FunctionDef>>(&item)) {
        return function->get();
    }
    return nullptr;
}

// Items that sit between two clauses without separating them: a signature
// line written above the next clause, or a `using` in a module body.
template <typename Item>
auto transparentBetweenClauses(const Item& item) -> bool {
    if constexpr (std::is_constructible_v<Item, std::unique_ptr<TypeAnnotation>>) {
        if (std::holds_alternative<std::unique_ptr<TypeAnnotation>>(item)) {
            return true;
        }
    }
    if constexpr (std::is_constructible_v<Item, std::unique_ptr<UsingBlock>>) {
        if (std::holds_alternative<std::unique_ptr<UsingBlock>>(item)) {
            return true;
        }
    }
    return false;
}

template <typename Item>
auto collectOverloads(
    const std::vector<Item>& items,
    std::unordered_map<std::string, std::map<std::string, std::vector<std::string>>>& signatures)
    -> void;

template <typename Item>
auto foldItems(std::vector<Item>& items, const GroupContext& context) -> void;

template <typename Item, typename Visit>
auto eachFunction(std::vector<Item>& items, const Visit& visit) -> void {
    for (auto& item : items) {
        if (auto* function = functionIn(item)) {
            if (!function->isSlot && !function->computedName) {
                visit(*function);
            }
        }
        if constexpr (std::is_constructible_v<Item, std::unique_ptr<VisibilityBlock>>) {
            if (auto* block = std::get_if<std::unique_ptr<VisibilityBlock>>(&item);
                block && *block) {
                eachFunction((*block)->items, visit);
            }
        }
    }
}

// Writes `@_` where a clause leaves out the receiver another clause of the
// same function matches: `let status() = ...` beside `let status(@Hero {
// health: 0 }) = ...` is `let status(@_) = ...`. Both take the receiver alone,
// so they are one function, and its clauses must agree on their parameters:
// BEAM refused the shorter one.
template <typename Item>
auto writeLeftOutReceivers(std::vector<Item>& items) -> void {
    // The parameter counts of each name's `@` clauses.
    std::map<std::string, std::set<std::size_t>> matching;
    eachFunction(items, [&](FunctionDef& function) {
        for (const auto& clause : function.clauses) {
            if (takesReceiverPattern(clause)) {
                matching[function.name].insert(clause.params.size());
            }
        }
    });
    if (matching.empty()) {
        return;
    }
    // A clause of as many parameters as an `@` clause beside it, whose first
    // is a bare pattern (`factor(_)` after `factor(@Gram)`, `capital([])`
    // before `capital(@[x | rest])`), left the `@` out. A pattern without `@`
    // matches an argument, so the clause takes one more than its neighbour,
    // and a call meant for both met only the `@` one. It is refused, and given
    // the `@` here so that nothing else is said about it.
    const auto missesAt = [](FunctionClause& clause) {
        auto& first = clause.params.front();
        if (!first.name && first.pattern && *first.pattern) {
            auto receiver = std::make_unique<Pattern>();
            receiver->location = (*first.pattern)->location;
            receiver->kind = ThisPattern{std::move(*first.pattern)};
            first.pattern = std::move(receiver);
            clause.missesReceiverAt = true;
        }
    };
    // The count of the `@` clause last seen, and the bare clauses written
    // since it, which the next `@` clause may be continued by.
    std::map<std::string, std::size_t> continued;
    std::map<std::string, std::vector<FunctionClause*>> pending;
    eachFunction(items, [&](FunctionDef& function) {
        const auto counts = matching.find(function.name);
        if (counts == matching.end()) {
            return;
        }
        for (auto& clause : function.clauses) {
            const auto count = clause.params.size();
            if (takesReceiverPattern(clause)) {
                continued[function.name] = count;
                for (auto* before : std::exchange(pending[function.name], {})) {
                    if (before->params.size() == count) {
                        missesAt(*before);
                    }
                }
                continue;
            }
            const auto last = continued.find(function.name);
            if (last != continued.end() && last->second == count) {
                missesAt(clause);
                continue;
            }
            if (!counts->second.contains(count + 1)) {
                if (count > 0) {
                    pending[function.name].push_back(&clause);
                }
                continue;
            }
            auto any = std::make_unique<Pattern>();
            any->location = clause.location;
            any->kind = WildcardPattern{};
            auto receiver = std::make_unique<Pattern>();
            receiver->location = clause.location;
            receiver->kind = ThisPattern{std::move(any)};
            Param param;
            param.pattern = std::move(receiver);
            param.location = clause.location;
            clause.params.insert(clause.params.begin(), std::move(param));
        }
    });
}

auto groupMake(MakeDef& make) -> void {
    writeLeftOutReceivers(make.body);
    // The overload decision looks at the whole block, the functions in its
    // `private do` / `public do` sections included.
    std::unordered_map<std::string, std::map<std::string, std::vector<std::string>>> signatures;
    collectOverloads(make.body, signatures);
    GroupContext context;
    context.functions = true;
    for (const auto& [key, set] : signatures) {
        if (set.size() < 2 || !separableOverloadSignatures(set)) {
            continue;
        }
        const auto slash = key.rfind('/');
        context.overloaded.insert({key.substr(0, slash), std::stoul(key.substr(slash + 1))});
    }
    foldItems(make.body, context);
}

auto groupTrait(TraitDef& trait) -> void {
    writeLeftOutReceivers(trait.body);
    GroupContext context;
    context.functions = true;
    foldItems(trait.body, context);
}

auto groupModule(ModuleDef& module) -> void {
    foldItems(module.body, GroupContext{});
}

auto groupCompiled(CompiledBlock& block) -> void {
    foldItems(block.items, GroupContext{});
}

template <typename Item>
auto collectOverloads(
    const std::vector<Item>& items,
    std::unordered_map<std::string, std::map<std::string, std::vector<std::string>>>& signatures)
    -> void {
    for (const auto& item : items) {
        if (const auto* function = std::get_if<std::unique_ptr<FunctionDef>>(&item)) {
            if (!*function) {
                continue;
            }
            const auto key =
                (*function)->name + "/" + std::to_string(makeFunctionArity(**function));
            for (const auto& clause : (*function)->clauses) {
                auto types = functionDispatchTypes(clause, "");
                std::string signature;
                for (const auto& type : types) {
                    signature += type + ",";
                }
                signatures[key].emplace(std::move(signature), std::move(types));
            }
        }
        if constexpr (std::is_constructible_v<Item, std::unique_ptr<VisibilityBlock>>) {
            if (const auto* block = std::get_if<std::unique_ptr<VisibilityBlock>>(&item);
                block && *block) {
                collectOverloads((*block)->items, signatures);
            }
        }
    }
}

template <typename Item>
auto foldItems(std::vector<Item>& items, const GroupContext& context) -> void {
    std::vector<Item> kept;
    kept.reserve(items.size());
    FunctionDef* open = nullptr;
    std::map<OverloadKey, FunctionDef*> declared;
    for (auto& item : items) {
        // Containers nested here group their own items first.
        std::visit(
            [&](auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ModuleDef>>) {
                    if (node) {
                        groupModule(*node);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<MakeDef>>) {
                    if (node) {
                        groupMake(*node);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<TraitDef>>) {
                    if (node) {
                        groupTrait(*node);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<CompiledBlock>>) {
                    if (node) {
                        groupCompiled(*node);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<VisibilityBlock>>) {
                    if (node) {
                        foldItems(node->items, context);
                    }
                }
            },
            item);

        auto* function = functionIn(item);
        const auto fold = [&](FunctionDef& into) {
            for (auto& clause : function->clauses) {
                into.clauses.push_back(std::move(clause));
            }
        };
        if (function && open && continuesGroup(context, *open, *function)) {
            fold(*open);
            continue;
        }
        // A free function's overloads are one function wherever the container
        // declares them: `pick(Integer)`, `pick(Integer, Integer)`,
        // `pick((Integer, Integer))` is two of `pick/1` around a `pick/2`.
        // Left as two FunctionDefs, each lowered with no sibling to tell its
        // clause apart from, so neither was guarded, and BEAM ran the first
        // for every call (kexhq/kex#974).
        if (function && !context.functions && !function->computedName) {
            const OverloadKey key{function->name, arityIn(context, *function)};
            if (auto earlier = declared.find(key);
                earlier != declared.end() && continuesGroup(context, *earlier->second, *function)) {
                fold(*earlier->second);
                continue;
            }
            declared[key] = function;
        }
        if (function) {
            open = function;
        } else if (!transparentBetweenClauses(item)) {
            open = nullptr;
        }
        kept.push_back(std::move(item));
    }
    items = std::move(kept);
}

} // namespace

auto groupFunctionClauses(Program& program) -> void {
    foldItems(program.items, GroupContext{});
}

} // namespace kex::ast

namespace kex::ast {

auto slotDeclaration(const MakeDef& serving, const std::string& name) -> const TypeAnnotation* {
    const auto find = [&](const auto& items) -> const TypeAnnotation* {
        for (const auto& item : items) {
            if (const auto* ann = std::get_if<std::unique_ptr<TypeAnnotation>>(&item);
                ann && *ann && (*ann)->name == name && (*ann)->implicitFrom) {
                return ann->get();
            }
        }
        return nullptr;
    };
    if (const auto* found = find(serving.body)) {
        return found;
    }
    for (const auto& item : serving.body) {
        if (const auto* block = std::get_if<std::unique_ptr<VisibilityBlock>>(&item);
            block && *block) {
            if (const auto* found = find((*block)->items)) {
                return found;
            }
        }
    }
    return nullptr;
}

namespace {

auto typeHeadName(const TypeExpr* type) -> std::string {
    if (!type) {
        return {};
    }
    if (const auto* named = std::get_if<TypeName>(&type->kind)) {
        return named->parts.empty() ? std::string{} : named->parts.back();
    }
    if (const auto* generic = std::get_if<GenericType>(&type->kind)) {
        return generic->name.parts.empty() ? std::string{} : generic->name.parts.back();
    }
    return {};
}

} // namespace

auto slotResultName(const FunctionDef& slot, const TypeAnnotation* declaration) -> std::string {
    for (const auto& clause : slot.clauses) {
        if (clause.returnAnnotation && *clause.returnAnnotation) {
            return typeHeadName(clause.returnAnnotation->get());
        }
    }
    if (!declaration || !declaration->type) {
        return {};
    }
    const TypeExpr* last = declaration->type.get();
    while (const auto* arrow = std::get_if<FunctionType>(&last->kind)) {
        if (!arrow->result) {
            break;
        }
        last = arrow->result.get();
    }
    auto name = typeHeadName(last);
    if (slot.isAsync && name != kex::names::kAsyncType) {
        return {};
    }
    return name;
}

auto slotKind(const FunctionDef& slot, const TypeAnnotation* declaration) -> SlotKind {
    const auto result = slotResultName(slot, declaration);
    if (slot.isAsync) {
        return result == kex::names::kAsyncType ? SlotKind::AsyncStop : SlotKind::Async;
    }
    return result == kex::names::kReplyType ? SlotKind::Reply : SlotKind::Answer;
}

} // namespace kex::ast
