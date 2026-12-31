#pragma once

// File-local helpers shared by the TypeChecker's implementation translation
// units. These were anonymous-namespace functions in typechecker.cxx; they
// live here (in kex::semantic::detail) so a split of the checker's functions
// across several .cxx files does not copy them.

#include "../ast/ast.hxx"
#include "../common/name_case.hxx"
#include "../common/well_known.hxx"
#include "imported_interfaces.hxx"
#include "types.hxx"

#include <algorithm>
#include <cctype>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace kex::semantic::detail {

// The type of a clause parameter written as an Integer literal, in a clause
// that writes its result (`let ^(2) -> Measure<Area>`): that value alone, so a
// call passing `2` selects this clause and a `3` the next. A clause that
// leaves its result to the body (`let fib(0) = 0`) answers like its siblings,
// and its literal stays an Integer. Null for any other parameter.
inline auto literalParameterType(const ast::FunctionClause& clause, const ast::Param& param)
    -> TypePtr {
    if (!clause.returnAnnotation || param.type || !param.pattern || !*param.pattern) {
        return nullptr;
    }
    const auto* literal = std::get_if<ast::LiteralPattern>(&(*param.pattern)->kind);
    if (!literal || literal->literal.type != TokenType::Integer) {
        return nullptr;
    }
    return Type::integerLiteral(literal->literal.value);
}

// A block or a capture: what takes its parameter types from where it is
// written, a function expected there (`{ |s| s + 1 }`, `&.name`, `~f`).
inline auto writtenFunction(const ast::Expr& e) -> bool {
    if (const auto* lambda = std::get_if<ast::Lambda>(&e.kind)) {
        return !lambda->params.empty();
    }
    if (const auto* capture = std::get_if<ast::CurryExpr>(&e.kind)) {
        return capture->argGroups.empty() && !capture->isOperator;
    }
    return std::holds_alternative<ast::ShorthandLambda>(e.kind);
}

// A function as above, or a value written with one in it: a list, a tuple, a
// map or a constructor call. Each part of it is typed from the type expected of
// that part.
inline auto holdsFunction(const ast::Expr& e) -> bool {
    const auto holds = [](const ast::ExprPtr& part) { return part && holdsFunction(*part); };
    if (const auto* list = std::get_if<ast::ListExpr>(&e.kind)) {
        return std::ranges::any_of(list->elements, holds);
    }
    if (const auto* tuple = std::get_if<ast::TupleExpr>(&e.kind)) {
        return std::ranges::any_of(tuple->elements, holds);
    }
    if (const auto* map = std::get_if<ast::MapExpr>(&e.kind)) {
        return std::ranges::any_of(
            map->entries, [&](const auto& entry) { return !entry.spread && holds(entry.value); });
    }
    if (const auto* call = std::get_if<ast::FunctionCall>(&e.kind)) {
        return kex::startsUppercase(call->name) && std::ranges::any_of(call->args, holds);
    }
    if (const auto* call = std::get_if<ast::DotCall>(&e.kind)) {
        return kex::startsUppercase(call->name) && std::ranges::any_of(call->args, holds);
    }
    return writtenFunction(e);
}

// `Void`, however it is written (`()`, the name): a result nothing reads.
inline auto isVoidLike(const TypePtr& t) -> bool {
    if (auto* p = std::get_if<PrimitiveType>(&t->kind)) {
        return p->kind == PrimitiveType::Void;
    }
    if (auto* tup = std::get_if<TupleType>(&t->kind)) {
        return tup->elements.empty();
    }
    if (auto* n = std::get_if<NamedType>(&t->kind)) {
        return n->typeArgs.empty() && n->name == kex::names::kVoidType;
    }
    return false;
}

// The receivers a call adds to a trait requirement's parameters: none for a
// higher-kinded trait's, which writes its receiver (`map : F<A> -> (A -> B) ->
// F<B>`), one for any other, whose receiver is implicit (`price :> Integer`).
inline auto implicitReceivers(const Signature& required) -> std::size_t {
    const bool written = !required.params.empty() && required.params.front() &&
                         std::holds_alternative<TypeApp>(required.params.front()->kind);
    return written ? 0 : 1;
}

// The parameters of a trait requirement a call passes besides its receiver:
// none for `describe : () -> String`, which takes nothing but the receiver.
inline auto requirementParams(const Signature& required) -> std::vector<TypePtr> {
    if (required.params.size() == 1 && required.params.front() &&
        isVoidLike(required.params.front())) {
        return {};
    }
    return required.params;
}

// How many arguments a call of a trait requirement passes, its receiver
// included.
inline auto requirementArity(const Signature& required) -> std::size_t {
    return requirementParams(required).size() + implicitReceivers(required);
}

// The name in `candidates` a misspelt `name` most likely meant: one differing
// only in case (a renamed `whereis` is now `whereIs`) first, then the closest
// within two edits. Empty when nothing is close.
inline auto closestName(const std::string& name, const std::vector<std::string>& candidates)
    -> std::string {
    auto lower = [](std::string text) {
        for (auto& c : text) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return text;
    };
    for (const auto& candidate : candidates) {
        if (lower(candidate) == lower(name)) {
            return candidate;
        }
    }
    auto distance = [](const std::string& a, const std::string& b) {
        std::vector<size_t> row(b.size() + 1);
        for (size_t j = 0; j <= b.size(); ++j) {
            row[j] = j;
        }
        for (size_t i = 1; i <= a.size(); ++i) {
            size_t diagonal = row[0];
            row[0] = i;
            for (size_t j = 1; j <= b.size(); ++j) {
                const size_t above = row[j];
                row[j] = std::min(
                    {row[j] + 1, row[j - 1] + 1, diagonal + (a[i - 1] == b[j - 1] ? 0 : 1)});
                diagonal = above;
            }
        }
        return row[b.size()];
    };
    std::string best;
    size_t bestDistance = 3;
    for (const auto& candidate : candidates) {
        if (const auto d = distance(name, candidate); d < bestDistance) {
            bestDistance = d;
            best = candidate;
        }
    }
    return best;
}

// Records `A.B.Name` — a type, trait or constant declared in `module A.B` —
// as a module reference for discovery, together with `A.B` itself. Nothing
// spells `a/b/name.kex`, and the resolver's container fallback reaches only
// the first segment (`a.kex`), so without the owner a file that names the
// declaration only this way never gets `a/b.kex` loaded. Whichever of the
// two is not a module, the resolver drops.
inline auto
recordWithOwner(std::unordered_set<std::string>& references, const std::string& qualified) -> void {
    const auto dot = qualified.rfind('.');
    if (dot != std::string::npos && qualified.find('.') < dot) {
        references.insert(qualified.substr(0, dot));
    }
    references.insert(qualified);
}

// A sum-type variant is constructor-shaped (TypeName or GenericType with a
// single-part name) if it's a bare `Name` or `Name(Args...)` — anything
// else (tuple/list/function/union/atom type exprs) means the TypeDef is a
// type alias, not a real ADT, and the whole def is skipped for exhaustiveness.
inline auto extractConstructorName(const ast::TypeExprPtr& variant) -> std::optional<std::string> {
    if (!variant) {
        return std::nullopt;
    }
    if (auto* tn = std::get_if<ast::TypeName>(&variant->kind)) {
        if (tn->parts.size() == 1) {
            return tn->parts[0];
        }
    }
    if (auto* gt = std::get_if<ast::GenericType>(&variant->kind)) {
        if (gt->name.parts.size() == 1) {
            return gt->name.parts[0];
        }
    }
    return std::nullopt;
}

inline auto headShapeOf(const TypePtr& type) -> TypePtr {
    if (!type) {
        return type;
    }
    if (auto* named = std::get_if<NamedType>(&type->kind)) {
        return Type::named(named->name);
    }
    return type;
}

inline auto substituteInterfaceGenerics(const TypePtr& type, const std::vector<TypePtr>& args)
    -> TypePtr {
    if (!type) {
        return type;
    }
    if (auto* var = std::get_if<TypeVar>(&type->kind)) {
        if (isGenericLetter(*var)) {
            auto index = static_cast<size_t>(-var->id - 1);
            if (index < args.size()) {
                return args[index];
            }
        }
        return type;
    }
    return mapTypeChildren(
        type, [&](const TypePtr& child) { return substituteInterfaceGenerics(child, args); });
}

// How many type parameters a record has, read back off its registered field
// types. A record's parameters occupy the negative TypeVar slots -1, -2, …
// (the convention `substituteInterfaceGenerics` consumes), so the highest
// slot any field mentions is the arity. Deriving it this way keeps LOCAL and
// IMPORTED records on one code path: the KexI reader assigns the same
// negative ids when it rebuilds an imported record's fields, and neither
// KexiRecord nor ImportedInterfaces carries a parameter LIST to consult.
inline auto recordTypeParamCount(const std::unordered_map<std::string, TypePtr>& fields) -> size_t {
    size_t count = 0;
    std::function<void(const TypePtr&)> scan = [&](const TypePtr& type) {
        if (!type) {
            return;
        }
        if (auto* var = std::get_if<TypeVar>(&type->kind)) {
            if (isGenericLetter(*var)) {
                count = std::max(count, static_cast<size_t>(-var->id));
            }
            return;
        }
        forEachTypeChild(type, scan);
    };
    for (const auto& [_, fieldType] : fields) {
        scan(fieldType);
    }
    return count;
}

// Match a record field's DECLARED type against the type of the value supplied
// for it, recording what each parameter slot was filled with. Two values for
// one parameter are joined by `join`, as a list's elements are: `Pair { a: 1,
// b: "s" }` is a `Pair<Integer | String>`, no `Pair<Integer>` (kexhq/kex#1405).
template <typename Join>
auto bindRecordTypeParams(
    const TypePtr& declared,
    const TypePtr& actual,
    std::unordered_map<int, TypePtr>& slots,
    const Join& join) -> void {
    if (!declared || !actual) {
        return;
    }
    if (auto* var = std::get_if<TypeVar>(&declared->kind)) {
        if (isInferenceVariable(*var)) {
            return;
        }
        // An open actual says nothing about the slot — `Box { items: [] }`
        // must stay `Box<Any>` rather than pinning A to the empty list's
        // placeholder variable.
        if (std::holds_alternative<UnknownType>(actual->kind) ||
            std::holds_alternative<TypeVar>(actual->kind)) {
            return;
        }
        if (const auto [slot, fresh] = slots.try_emplace(var->id, actual); !fresh) {
            slot->second = join(slot->second, actual);
        }
        return;
    }
    if (auto* named = std::get_if<NamedType>(&declared->kind)) {
        auto* other = std::get_if<NamedType>(&actual->kind);
        if (!other || other->typeArgs.size() != named->typeArgs.size()) {
            return;
        }
        for (size_t i = 0; i < named->typeArgs.size(); ++i) {
            bindRecordTypeParams(named->typeArgs[i], other->typeArgs[i], slots, join);
        }
        return;
    }
    if (auto* list = std::get_if<ListType>(&declared->kind)) {
        if (auto* other = std::get_if<ListType>(&actual->kind)) {
            bindRecordTypeParams(list->element, other->element, slots, join);
        }
        return;
    }
    if (auto* optional = std::get_if<OptionalType>(&declared->kind)) {
        if (auto* other = std::get_if<OptionalType>(&actual->kind)) {
            bindRecordTypeParams(optional->inner, other->inner, slots, join);
        }
        return;
    }
    if (auto* map = std::get_if<MapType>(&declared->kind)) {
        if (auto* other = std::get_if<MapType>(&actual->kind)) {
            bindRecordTypeParams(map->key, other->key, slots, join);
            bindRecordTypeParams(map->value, other->value, slots, join);
        }
        return;
    }
    if (auto* tuple = std::get_if<TupleType>(&declared->kind)) {
        auto* other = std::get_if<TupleType>(&actual->kind);
        if (!other || other->elements.size() != tuple->elements.size()) {
            return;
        }
        for (size_t i = 0; i < tuple->elements.size(); ++i) {
            bindRecordTypeParams(tuple->elements[i], other->elements[i], slots, join);
        }
        return;
    }
    if (auto* fn = std::get_if<FuncType>(&declared->kind)) {
        auto* other = std::get_if<FuncType>(&actual->kind);
        if (!other || other->params.size() != fn->params.size()) {
            return;
        }
        for (size_t i = 0; i < fn->params.size(); ++i) {
            bindRecordTypeParams(fn->params[i], other->params[i], slots, join);
        }
        bindRecordTypeParams(fn->result, other->result, slots, join);
        return;
    }
}

// The primitive numbers, as a constraint: `N: Number` is what `n - 1` leaves
// on an unannotated `n`, and the checker decides it by the type's shape
// (TraitRegistry::satisfiesStructurally), not from any declaration. A value
// known only by one of these is a primitive number, so it has the built-in
// operators. Every other trait gives a value exactly the operators the trait
// itself declares, and nothing more by being named here.
inline auto primitiveNumberTrait(const std::string& trait) -> bool {
    return trait == kex::names::kNumberTrait || trait == kex::names::kIntegerType ||
           trait == kex::names::kFloatType;
}

// The trait a value is written as, `x: Comparable`, or "" for any other type.
// Such a value is SOME type that implements the trait, and two of them can be
// two different types; a bound type variable, `A is Comparable`, is one type.
// The primitive numbers are left out: any two of them have the built-in order
// and arithmetic.
inline auto traitOnlyValue(const TypePtr& type) -> std::string {
    const auto* bound = std::get_if<ConstrainedType>(&type->kind);
    return bound && bound->genericId == 0 && bound->varName == bound->traitName &&
                   !primitiveNumberTrait(bound->traitName)
               ? bound->traitName
               : std::string();
}

// Whether `known` already offers `function`'s parameters: the prelude serves
// a module's functions as receiver functions too (`Parsing.Input.peekAt` from
// `kex_prelude`), and the same function from both was "ambiguous".
inline auto
offeredAlready(const std::vector<const ImportedFunction*>& known, const ImportedFunction& function)
    -> bool {
    return std::any_of(known.begin(), known.end(), [&](const ImportedFunction* other) {
        const auto& left = other->signature.params;
        const auto& right = function.signature.params;
        if (left.size() != right.size()) {
            return false;
        }
        for (size_t i = 0; i < left.size(); ++i) {
            if (typeToString(left[i]) != typeToString(right[i])) {
                return false;
            }
        }
        return true;
    });
}

// A trailing block that reaches its parameter only by skipping defaulted ones
// (`f(attributes = {}, children)` called as `f do … end`) is passed by that
// parameter's label instead. Both backends already fill the skipped defaults
// for a labelled argument; positionally the block would land in `attributes`.
// A call that already labels arguments keeps the block where it is, since
// the hint was matched against those as if they were positional.
//
// The checker walks the AST as const, but annotating the tree is part of its
// job here exactly as setting `Lambda::collection` is, so the cast is safe:
// every node is owned by a Program the caller holds mutably.
template <typename Call>
auto passBlockByLabel(const Call& node, const std::string& label) -> void {
    auto& call = const_cast<Call&>(node);
    if (label.empty() || !call.block || !call.namedArgs.empty()) {
        return;
    }
    call.namedArgs.emplace_back(label, std::move(*call.block));
    call.block.reset();
}

// Binds the type variables of a signature parameter to the matching parts of
// the argument's type, wherever they sit: bare, a list's element, or inside
// `A?`, `Result<A, E>`, a map or a tuple. Only a bare `A` and `[A]` used to
// bind, so a block over an Optional or a Result kept an open hint, and
// `found.map { |x, y| … }` over a record was accepted as if it destructured a
// tuple: BEAM handed back a partial application where the walker ran it.
template <typename Resolve>
auto bindHintVars(
    const TypePtr& sigP,
    const TypePtr& argRaw,
    std::unordered_map<int, TypePtr>& sub,
    const Resolve& resolve) -> void {
    const auto argT = resolve(argRaw);
    if (auto* tv = std::get_if<TypeVar>(&sigP->kind)) {
        sub.emplace(tv->id, argT);
    } else if (auto* list = std::get_if<ListType>(&sigP->kind)) {
        if (auto* argList = std::get_if<ListType>(&argT->kind)) {
            bindHintVars(list->element, argList->element, sub, resolve);
        }
    } else if (auto* opt = std::get_if<OptionalType>(&sigP->kind)) {
        if (auto* argOpt = std::get_if<OptionalType>(&argT->kind)) {
            bindHintVars(opt->inner, argOpt->inner, sub, resolve);
        }
    } else if (auto* map = std::get_if<MapType>(&sigP->kind)) {
        if (auto* argMap = std::get_if<MapType>(&argT->kind)) {
            bindHintVars(map->key, argMap->key, sub, resolve);
            bindHintVars(map->value, argMap->value, sub, resolve);
        }
    } else if (auto* tuple = std::get_if<TupleType>(&sigP->kind)) {
        auto* argTuple = std::get_if<TupleType>(&argT->kind);
        if (argTuple && argTuple->elements.size() == tuple->elements.size()) {
            for (size_t i = 0; i < tuple->elements.size(); i++) {
                bindHintVars(tuple->elements[i], argTuple->elements[i], sub, resolve);
            }
        }
    } else if (auto* named = std::get_if<NamedType>(&sigP->kind)) {
        auto* argNamed = std::get_if<NamedType>(&argT->kind);
        if (argNamed && argNamed->name == named->name &&
            argNamed->typeArgs.size() == named->typeArgs.size()) {
            for (size_t i = 0; i < named->typeArgs.size(); i++) {
                bindHintVars(named->typeArgs[i], argNamed->typeArgs[i], sub, resolve);
            }
        }
    } else if (auto* app = std::get_if<TypeApp>(&sigP->kind)) {
        // A higher-kinded requirement's `F<A>` against what the receiver
        // applies: `M<Integer>` (or a `[Integer]`) makes the block's A an
        // Integer, where `xs.into { |x| ... }` had left it to the body.
        if (const auto applied = applicationOf(argT);
            applied && applied->args.size() == app->args.size()) {
            for (size_t i = 0; i < app->args.size(); i++) {
                bindHintVars(app->args[i], applied->args[i], sub, resolve);
            }
        }
    }
}

// The type of field `name` of a structural record type, through an
// intersection (`{ name: String } & R`), or null.
inline auto structuralField(const TypePtr& type, const std::string& name) -> TypePtr {
    if (const auto* record = std::get_if<RecordType>(&type->kind)) {
        for (const auto& [fieldName, fieldType] : record->fields) {
            if (fieldName == name) {
                return fieldType;
            }
        }
    }
    if (const auto* intersection = std::get_if<IntersectionType>(&type->kind)) {
        for (const auto& member : intersection->members) {
            if (auto found = member ? structuralField(member, name) : nullptr) {
                return found;
            }
        }
    }
    return nullptr;
}

// A bare `~f` capture — no argument groups, no operator, unqualified. Like a
// shorthand lambda, it needs the callee's signature to know what it's being
// checked against, so it's deferred to the contextual (hinted) pass.
inline auto isBareCapture(const ast::Expr* e) -> bool {
    if (!e) {
        return false;
    }
    return std::holds_alternative<ast::CurryExpr>(e->kind) && writtenFunction(*e);
}

// While it lives, the `.try`s written directly in one block's body (not in a
// block nested in it, not under a `trying`) are collected into `tries`.
struct BlockTries {
    using Tries = std::vector<std::pair<SourceLocation, TypePtr>>;
    BlockTries(Tries*& slot, int& depth, int blockDepth)
        : m_slot(slot),
          m_depth(depth),
          m_savedSlot(std::exchange(slot, &tries)),
          m_savedDepth(std::exchange(depth, blockDepth)) {}
    ~BlockTries() {
        m_slot = m_savedSlot;
        m_depth = m_savedDepth;
    }
    BlockTries(const BlockTries&) = delete;
    auto operator=(const BlockTries&) -> BlockTries& = delete;
    Tries tries;

private:
    Tries*& m_slot;
    int& m_depth;
    Tries* m_savedSlot;
    int m_savedDepth;
};

// Where a function is declared, as its signatures record it: the first
// clause at the written name, each other at the clause. The provisional
// signatures a caller checked before the definition binds to carry it too,
// so tooling shows every call's declaration (kexhq/kex#1596).
inline auto declarationSite(const ast::FunctionDef& def, const ast::FunctionClause& clause)
    -> SourceLocation {
    return &clause == &def.clauses.front() && def.nameLocation.line > 0 ? def.nameLocation
                                                                        : clause.location;
}

} // namespace kex::semantic::detail
