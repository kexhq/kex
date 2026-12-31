#include "../ast/function_groups.hxx"
#include "../common/integer_range.hxx"
#include "../common/name_case.hxx"
#include "../ast/type_text.hxx"
#include "../common/type_def_utils.hxx"
#include "../common/mangle.hxx"
#include "resolve_core.hxx"
#include "typechecker.hxx"
#include "typechecker_internal.hxx"
#include "../ast/walk.hxx"
#include "analyzer.hxx"
#include "../common/named_arguments.hxx"
#include "../common/source_name.hxx"
#include "../common/well_known.hxx"
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <limits>
#include <set>
#include <unordered_set>
#include <utility>

namespace kex::semantic {

using namespace kex::semantic::detail;

auto TypeChecker::argFit(
    const TypePtr& type, const TypePtr& param, const WrittenArgs& written, std::size_t index) const
    -> ArgFit {
    if (argMatchesParam(type, param)) {
        return ArgFit::Type;
    }
    return index < written.size() && written[index] && literalCoercesTo(*written[index], param)
               ? ArgFit::Literal
               : ArgFit::None;
}

auto TypeChecker::importedCallHints(
    const std::string& name, const std::vector<TypePtr>& argTypes, bool isDotCall) const
    -> std::vector<Signature> {
    auto imported =
        importedHintSignatures(name, isDotCall && !argTypes.empty() ? argTypes.front() : nullptr);
    // A `using` brings a module's functions in for a bare call as well as a
    // dot call: `scope "/api" do ... end` under `using Rodolfo` must see
    // `scope`'s `Block<[Entry]>`, or its body is not collected and the call
    // gets only the last statement — `checkCall` already offers them.
    for (const auto* function : usingImportedFunctions(name, /*asFunction=*/isDotCall)) {
        imported.push_back(function->signature);
    }
    return imported;
}

auto TypeChecker::resolveBlockHints(
    const std::string& name,
    const std::vector<TypePtr>& nonBlockArgTypes,
    const WrittenArgs& written,
    bool isDotCall,
    bool* collection,
    std::string* skippedTo,
    std::optional<std::size_t> writtenParams,
    bool* undecided) -> std::vector<TypePtr> {
    if (skippedTo) {
        skippedTo->clear();
    }
    const auto imported = importedCallHints(name, nonBlockArgTypes, isDotCall);
    const std::vector<Signature>* sigs = nullptr;
    if (auto scoped = m_scopedDeclaredSignatures.find(m_currentModulePath + "\n" + name);
        !m_currentModulePath.empty() && scoped != m_scopedDeclaredSignatures.end()) {
        sigs = &scoped->second;
    } else if (auto user = m_userSignatures.find(name); user != m_userSignatures.end()) {
        sigs = &user->second;
    }
    auto functionIt = isDotCall ? m_receiverSignatures.find(name) : m_receiverSignatures.end();
    // The function a record field holds, called with the block, when nothing
    // else answers the name: the call's candidate as checkCallCore matches it.
    const auto field = [&]() -> std::optional<std::pair<Signature, std::string>> {
        if (!isDotCall) {
            return std::nullopt;
        }
        auto withBlock = nonBlockArgTypes;
        withBlock.push_back(Type::unknown());
        return calledFieldSignature(name, withBlock);
    }();
    if (!sigs && imported.empty() && functionIt == m_receiverSignatures.end() && !field) {
        return {};
    }

    struct Candidate {
        std::vector<TypePtr> hints;
        bool collection;
        bool concreteReceiver;
        // The block parameter's name when defaulted parameters lie between
        // the call's arguments and it; empty when the block is next.
        std::string skippedTo;
        // A literal argument is written for its parameter's type.
        bool byLiteral;
    };
    std::vector<Candidate> candidates;
    auto hintsFrom = [&](const Signature& sig) -> void {
        // Parameters the call skips between its arguments and the block must
        // all have defaults: `f(attributes = {}, children)` called as
        // `f do … end` still hands its block to `children` (kexhq/kex#554).
        // Only a slot that cannot take the block is skipped: `Retry.run do …
        // end` hands it to `operation`, its first parameter, however many
        // defaulted ones follow.
        if (sig.params.size() < nonBlockArgTypes.size() + 1) {
            return;
        }
        if (sig.params.size() != nonBlockArgTypes.size() + 1 &&
            sig.requiredParams.value_or(sig.params.size()) > nonBlockArgTypes.size() + 1) {
            return;
        }
        // The parameter the block goes to: the next one where it takes a
        // function, whatever defaulted ones follow it, else the last.
        const auto& next = resolve(sig.params[nonBlockArgTypes.size()]);
        const bool takesNext = std::holds_alternative<FuncType>(next->kind);
        const auto& taking = takesNext ? next : sig.params.back();
        auto* blockParam = std::get_if<FuncType>(&taking->kind);
        // A parameter that takes a function or something else takes the
        // block as that function (`replace : ... (String | (Match -> String))`).
        if (auto* either = std::get_if<UnionType>(&taking->kind); !blockParam && either) {
            for (const auto& member : either->members) {
                if (auto* function = std::get_if<FuncType>(&member->kind)) {
                    if (blockParam) {
                        return;
                    }
                    blockParam = function;
                }
            }
        }
        if (!blockParam) {
            return;
        }

        bool byLiteral = false;
        for (size_t i = 0; i < nonBlockArgTypes.size(); i++) {
            const auto fit = argFit(nonBlockArgTypes[i], sig.params[i], written, i);
            if (fit == ArgFit::None) {
                return;
            }
            byLiteral = byLiteral || fit == ArgFit::Literal;
        }

        // Map the signature's type variables to concrete types from the actual
        // args, whatever their ids. Negative ids are table generics; a make
        // block's `:>` function compiled in this same unit (the prelude's own
        // `reduce :> A -> ...`) carries ordinary variables instead, and one
        // already bound by an unrelated caller would otherwise hand that
        // caller's type to every later block (kexhq/kex#408). This only
        // computes hints: nothing here is unified.
        std::unordered_map<int, TypePtr> sub;
        for (size_t i = 0; i < nonBlockArgTypes.size(); i++) {
            bindHintVars(sig.params[i], nonBlockArgTypes[i], sub, [&](const TypePtr& t) {
                return mergedApplications(t);
            });
        }

        // Inside the parameter too: Map's `filterMap` takes `(A, B) -> C?`,
        // and its block's `|k, v|` stayed `A` and `B`, so anything it
        // answered fitted (`k else None` passed for an Optional).
        std::function<TypePtr(const TypePtr&)> applySubst = [&](const TypePtr& t) -> TypePtr {
            if (auto* tv = std::get_if<TypeVar>(&t->kind)) {
                auto it2 = sub.find(tv->id);
                if (it2 != sub.end()) {
                    return it2->second;
                }
                return t;
            }
            return mapTypeChildren(t, applySubst);
        };

        std::vector<TypePtr> hints;
        for (const auto& p : blockParam->params) {
            hints.push_back(applySubst(p));
        }
        auto result = resolve(blockParam->result);
        bool isCollection = blockParam->block && std::holds_alternative<ListType>(result->kind);
        std::string skipped;
        if (!takesNext && sig.params.size() != nonBlockArgTypes.size() + 1) {
            if (sig.paramNames.empty()) {
                return;
            }
            skipped = sig.paramNames.back();
        }
        candidates.push_back(
            {std::move(hints), isCollection,
             isDotCall && !sig.params.empty() && !isOpenType(sig.params.front()),
             std::move(skipped), byLiteral});
    };

    if (functionIt != m_receiverSignatures.end()) {
        for (const auto& sig : functionIt->second) {
            hintsFrom(sig);
        }
    }
    for (const auto& sig : imported) {
        hintsFrom(sig);
    }
    if (sigs) {
        for (const auto& sig : *sigs) {
            hintsFrom(sig);
        }
    }
    // A receiver typed by a bounded constructor letter (`xs: M<Integer>` under
    // `M is Monad`) is answered by the higher-kinded traits' requirements
    // alone, as the call itself is (§8.2): `xs.into { |x| ... }` takes an
    // Integer.
    if (isDotCall && !nonBlockArgTypes.empty()) {
        const auto receiver = resolve(nonBlockArgTypes.front());
        if (const auto* applied = std::get_if<TypeApp>(&receiver->kind);
            applied && !std::holds_alternative<NamedType>(resolve(applied->head)->kind)) {
            if (const auto requirements = m_higherKindedRequirements.find(name);
                requirements != m_higherKindedRequirements.end()) {
                candidates.clear();
                for (const auto& sig : requirements->second) {
                    hintsFrom(sig);
                }
            }
        }
    }

    if (field && candidates.empty()) {
        hintsFrom(field->first);
    }
    // `this` in a trait's default is answered by the trait's requirement, in
    // the default's own letters: `this.fold(None) do |acc, item|` under
    // `fold :> A -> (A -> T -> A) -> A` hands `item` the default's `T`, which
    // stands for every type, not a fresh one any type fills.
    if (isDotCall && m_currentTrait && !nonBlockArgTypes.empty() &&
        isThisPlaceholder(resolve(nonBlockArgTypes.front()))) {
        std::vector<Signature> own;
        for (const auto& required : m_currentTrait->requiredFunctions) {
            if (required.name == name) {
                own.push_back(traitRequirementInDefault(required));
            }
        }
        if (!own.empty()) {
            candidates.clear();
            for (const auto& sig : own) {
                hintsFrom(sig);
            }
        }
    }

    if (candidates.empty()) {
        return {};
    }
    // An overload for what the arguments are comes before one a literal among
    // them could be written for.
    if (std::ranges::any_of(candidates, [](const Candidate& c) { return !c.byLiteral; })) {
        std::erase_if(candidates, [](const Candidate& c) { return c.byLiteral; });
    }
    // A receiver of known type is matched exactly by the overloads written for
    // it; one that accepts anything (an untyped or trait-bounded receiver)
    // only guesses, so it does not get a say once a concrete one fits.
    if (isDotCall && !nonBlockArgTypes.empty() && !isOpenType(nonBlockArgTypes.front()) &&
        std::any_of(candidates.begin(), candidates.end(), [](const Candidate& c) {
            return c.concreteReceiver;
        })) {
        std::erase_if(candidates, [](const Candidate& c) { return !c.concreteReceiver; });
    }
    // Overloads that take blocks of different shapes (`times` with the index
    // or without): the block as written says which one it is for.
    if (writtenParams && std::any_of(candidates.begin(), candidates.end(), [&](const Candidate& c) {
            return c.hints.size() == *writtenParams;
        })) {
        std::erase_if(
            candidates, [&](const Candidate& c) { return c.hints.size() != *writtenParams; });
    }
    // UFCS lets a plain call like `times(3) do ... end` match both a local
    // `times(n, block)` and an unrelated `Integer.times(block)` visible as a
    // free function. When such same-arity candidates disagree on the
    // block's shape (its declared arity, or whether it collects body
    // expressions as a `Block<[X]>`), trusting whichever matched first can
    // hand back a hint (and collection flag) for the WRONG candidate —
    // reporting a bogus arity mismatch, or silently dropping the collection
    // behavior the call actually needs (kexhq/kex#321). Stay permissive
    // instead: no reliable single shape to hint from.
    for (const auto& c : candidates) {
        if (c.hints.size() != candidates.front().hints.size() ||
            c.collection != candidates.front().collection) {
            if (collection) {
                *collection = false;
            }
            if (undecided) {
                *undecided = true;
            }
            return {};
        }
    }
    if (collection) {
        *collection = candidates.front().collection;
    }
    if (skippedTo && std::all_of(candidates.begin(), candidates.end(), [&](const Candidate& c) {
            return !c.skippedTo.empty() && c.skippedTo == candidates.front().skippedTo;
        })) {
        *skippedTo = candidates.front().skippedTo;
    }
    std::vector<std::vector<TypePtr>> hintSets;
    for (const auto& c : candidates) {
        hintSets.push_back(c.hints);
    }
    return agreedHints(hintSets);
}

// A type that accepts anything a caller passes: not yet known (a variable,
// Unknown), or only bounded by a trait.
auto TypeChecker::isOpenType(const TypePtr& type) -> bool {
    auto resolved = resolve(type);
    return std::holds_alternative<TypeVar>(resolved->kind) ||
           std::holds_alternative<UnknownType>(resolved->kind) ||
           std::holds_alternative<ConstrainedType>(resolved->kind);
}

// The block-parameter hints every candidate agrees on. Candidates that agree
// on a block's SHAPE can still disagree on its parameter types, and that is
// the normal case when the receiver's type is not known: `items.reduce("")`
// on an untyped `items` matches both `String.reduce` and the list `reduce`.
// Taking the first one typed the element as Char and rejected a valid
// program (kexhq/kex#408). A position they disagree on is left Unknown, which
// inferBlock turns into a fresh variable.
auto TypeChecker::agreedHints(const std::vector<std::vector<TypePtr>>& hintSets)
    -> std::vector<TypePtr> {
    if (hintSets.empty()) {
        return {};
    }
    auto hints = hintSets.front();
    for (size_t i = 0; i < hints.size(); ++i) {
        auto first = resolve(hints[i]);
        for (size_t c = 1; c < hintSets.size(); ++c) {
            if (i >= hintSets[c].size() || !typesEqual(first, resolve(hintSets[c][i]))) {
                hints[i] = Type::unknown();
                break;
            }
        }
    }
    return hints;
}

auto TypeChecker::namedArgHints(
    const std::string& name,
    const std::string& label,
    const std::vector<TypePtr>& positional,
    const std::vector<std::pair<std::string, TypePtr>>& labelled,
    const WrittenArgs& written,
    bool isDotCall,
    HintFor hintFor) -> std::vector<TypePtr> {
    auto candidates = importedCallHints(name, positional, isDotCall);
    if (auto user = m_userSignatures.find(name); user != m_userSignatures.end()) {
        candidates.insert(candidates.begin(), user->second.begin(), user->second.end());
    }
    if (isDotCall) {
        if (auto own = m_receiverSignatures.find(name); own != m_receiverSignatures.end()) {
            candidates.insert(candidates.begin(), own->second.begin(), own->second.end());
        }
    }
    std::vector<std::vector<TypePtr>> hintSets;
    std::vector<std::vector<TypePtr>> byLiteralSets;
    for (const auto& signature : candidates) {
        // A receiver prepended to `params` has no name of its own.
        if (signature.paramNames.size() > signature.params.size()) {
            continue;
        }
        const auto unnamed = signature.params.size() - signature.paramNames.size();
        const auto placeOf = [&](const std::string& wanted) -> std::optional<std::size_t> {
            const auto named =
                std::find(signature.paramNames.begin(), signature.paramNames.end(), wanted);
            if (named == signature.paramNames.end()) {
                return std::nullopt;
            }
            return static_cast<std::size_t>(named - signature.paramNames.begin()) + unnamed;
        };
        const auto place = placeOf(label);
        const auto* function =
            place ? std::get_if<FuncType>(&resolve(signature.params[*place])->kind) : nullptr;
        if (!place || (!function && hintFor == HintFor::Block) ||
            positional.size() > signature.params.size()) {
            continue;
        }
        // What the other arguments make of the letters it shares with them:
        // `notify: A -> Void` beside `value: A` takes what `value` is.
        std::unordered_map<int, TypePtr> passed;
        bool fits = true;
        bool byLiteral = false;
        const auto pass = [&](std::size_t at, const TypePtr& type, std::size_t index) {
            const auto fit = argFit(type, signature.params[at], written, index);
            fits = fits && fit != ArgFit::None;
            byLiteral = byLiteral || fit == ArgFit::Literal;
            bindHintVars(signature.params[at], type, passed, [&](const TypePtr& t) {
                return mergedApplications(t);
            });
        };
        for (std::size_t i = 0; i < positional.size(); ++i) {
            pass(i, positional[i], i);
        }
        for (std::size_t i = 0; i < labelled.size(); ++i) {
            if (const auto at = placeOf(labelled[i].first)) {
                pass(*at, labelled[i].second, positional.size() + i);
            } else {
                fits = false;
            }
        }
        if (!fits) {
            continue;
        }
        const std::function<TypePtr(const TypePtr&)> atCall = [&](const TypePtr& type) -> TypePtr {
            if (const auto id = typeVariableId(type)) {
                const auto found = passed.find(*id);
                return found == passed.end() ? type : found->second;
            }
            return mapTypeChildren(type, atCall);
        };
        std::vector<TypePtr> hints;
        if (hintFor == HintFor::Value) {
            hints.push_back(atCall(signature.params[*place]));
        } else {
            for (const auto& param : function->params) {
                hints.push_back(atCall(param));
            }
        }
        (byLiteral ? byLiteralSets : hintSets).push_back(std::move(hints));
    }
    if (hintSets.empty()) {
        hintSets = std::move(byLiteralSets);
    }
    for (const auto& set : hintSets) {
        if (set.size() != hintSets.front().size()) {
            return {};
        }
    }
    return agreedHints(hintSets);
}

// Whether a plain call of `name` can only be the call on its first argument:
// `map(["a"], &.size)` is `["a"].map(&.size)`, as no function of its own is
// called `map` here. Its block is then typed from that receiver; from every
// `map` there is, its parameter had no type and `&.nope` passed.
auto TypeChecker::onlyOnReceiver(const std::string& name) const -> bool {
    std::vector<Signature> visible;
    std::set<std::string> hidden;
    if (lookupVar(name) || reachableFreeFunctions(name, false, visible, hidden) ||
        !usingImportedFunctions(name, /*asFunction=*/false).empty()) {
        return false;
    }
    return !m_importedInterfaces ||
           std::none_of(
               m_importedInterfaces->modules.begin(), m_importedInterfaces->modules.end(),
               [&](const auto& module) {
                   return module.second.automaticImport && module.second.exports.contains(name);
               });
}

auto TypeChecker::resolveArgHints(
    const std::string& name,
    const std::vector<TypePtr>& argTypes,
    const WrittenArgs& written,
    size_t slArgIdx,
    bool isDotCall,
    HintFor hintFor) -> std::vector<TypePtr> {
    const auto imported = importedCallHints(name, argTypes, isDotCall);
    const std::vector<Signature>* sigs = nullptr;
    if (auto scoped = m_scopedDeclaredSignatures.find(m_currentModulePath + "\n" + name);
        !m_currentModulePath.empty() && scoped != m_scopedDeclaredSignatures.end()) {
        sigs = &scoped->second;
    } else if (auto user = m_userSignatures.find(name); user != m_userSignatures.end()) {
        sigs = &user->second;
    }
    auto functionIt = isDotCall ? m_receiverSignatures.find(name) : m_receiverSignatures.end();
    // The function a record field holds, when nothing else answers the name.
    const auto field = isDotCall ? calledFieldSignature(name, argTypes) : std::nullopt;
    if (!sigs && imported.empty() && functionIt == m_receiverSignatures.end() && !field) {
        return {};
    }

    bool byLiteral = false;
    auto hintsFrom = [&](const Signature& sig) -> std::vector<TypePtr> {
        byLiteral = false;
        if (sig.params.size() != argTypes.size()) {
            return {};
        }
        if (slArgIdx >= sig.params.size()) {
            return {};
        }
        auto* funcParam = std::get_if<FuncType>(&sig.params[slArgIdx]->kind);
        if (!funcParam && hintFor == HintFor::Block) {
            return {};
        }

        // All non-SL positions must match.
        for (size_t i = 0; i < argTypes.size(); i++) {
            if (i == slArgIdx) {
                continue;
            }
            const auto fit = argFit(argTypes[i], sig.params[i], written, i);
            if (fit == ArgFit::None) {
                return {};
            }
            byLiteral = byLiteral || fit == ArgFit::Literal;
        }

        // Build generic substitution from the concrete args.
        std::unordered_map<int, TypePtr> sub;
        for (size_t i = 0; i < argTypes.size(); i++) {
            if (i != slArgIdx) {
                bindHintVars(sig.params[i], argTypes[i], sub, [&](const TypePtr& t) {
                    return mergedApplications(t);
                });
            }
        }

        // Inside the parameter too: Map's `filterMap` takes `(A, B) -> C?`,
        // and its block's `|k, v|` stayed `A` and `B`, so anything it
        // answered fitted (`k else None` passed for an Optional).
        std::function<TypePtr(const TypePtr&)> applySubst = [&](const TypePtr& t) -> TypePtr {
            if (auto* tv = std::get_if<TypeVar>(&t->kind)) {
                auto it2 = sub.find(tv->id);
                if (it2 != sub.end()) {
                    return it2->second;
                }
                return t;
            }
            return mapTypeChildren(t, applySubst);
        };

        if (hintFor == HintFor::Value) {
            return {applySubst(sig.params[slArgIdx])};
        }
        std::vector<TypePtr> hints;
        for (const auto& p : funcParam->params) {
            hints.push_back(applySubst(p));
        }
        return hints;
    };

    // Every candidate that fits, not the first: see agreedHints. As in
    // resolveBlockHints, a known receiver silences the overloads that would
    // accept any receiver.
    std::vector<std::vector<TypePtr>> hintSets;
    std::vector<std::vector<TypePtr>> concreteSets;
    std::vector<std::vector<TypePtr>> byLiteralSets;
    const bool knownReceiver = isDotCall && !argTypes.empty() && !isOpenType(argTypes.front());
    const auto consider = [&](const Signature& sig) {
        auto hints = hintsFrom(sig);
        if (hints.empty()) {
            return;
        }
        if (byLiteral) {
            byLiteralSets.push_back(std::move(hints));
            return;
        }
        if (knownReceiver && !sig.params.empty() && !isOpenType(sig.params.front())) {
            concreteSets.push_back(hints);
        }
        hintSets.push_back(std::move(hints));
    };
    if (functionIt != m_receiverSignatures.end()) {
        for (const auto& sig : functionIt->second) {
            consider(sig);
        }
    }
    for (const auto& sig : imported) {
        consider(sig);
    }
    if (sigs) {
        for (const auto& sig : *sigs) {
            consider(sig);
        }
    }
    if (field && hintSets.empty()) {
        consider(field->first);
    }
    // A receiver typed by a bounded constructor letter (`xs: M<Integer>` under
    // `M is Monad`) is answered by the higher-kinded traits' requirements
    // alone, as the call itself is (§8.2): their `F<A>` makes the block's A
    // an Integer.
    if (isDotCall && !argTypes.empty()) {
        const auto receiver = resolve(argTypes.front());
        if (const auto* applied = std::get_if<TypeApp>(&receiver->kind);
            applied && !std::holds_alternative<NamedType>(resolve(applied->head)->kind)) {
            if (const auto requirements = m_higherKindedRequirements.find(name);
                requirements != m_higherKindedRequirements.end()) {
                hintSets.clear();
                concreteSets.clear();
                byLiteralSets.clear();
                for (const auto& sig : requirements->second) {
                    consider(sig);
                }
            }
        }
    }
    if (!concreteSets.empty()) {
        hintSets = std::move(concreteSets);
    } else if (hintSets.empty()) {
        hintSets = std::move(byLiteralSets);
    }
    for (const auto& set : hintSets) {
        if (set.size() != hintSets.front().size()) {
            return {};
        }
    }
    return agreedHints(hintSets);
}

auto TypeChecker::inferBlock(const ast::Expr& blockExpr, const std::vector<TypePtr>& hintParams)
    -> TypePtr {
    auto type = inferBlockAt(blockExpr, hintParams);
    m_typeMap[&blockExpr] = type;
    return type;
}

auto TypeChecker::inferBlockAt(const ast::Expr& blockExpr, const std::vector<TypePtr>& hintParams)
    -> TypePtr {
    if (!hintParams.empty()) {
        m_blockHints[&blockExpr] = hintParams;
    }
    if (auto* lam = std::get_if<ast::Lambda>(&blockExpr.kind)) {
        if (lam->params.empty() && !lam->collection) {
            // A function of none, whatever is expected: the call compares it
            // with its parameter, and what it answers is what the call's
            // letters take. Left unknown, `Task.start { "text" }` was a
            // `Task<A>`, and its result passed for an Integer.
            return inferExpr(blockExpr);
        }
        // `pairs.map { |glyph, words| … }` over `[(String, String)]` spreads
        // each element across the parameters on both backends, so the
        // parameters are typed by the tuple's elements, not each by the whole
        // tuple. `glyph` was `(String, String)` and passing it on to a
        // `String` parameter was rejected (kexhq/kex#537). The function-type
        // comparison accepts the block's shape (argMatchesParam).
        auto spreadHints = hintParams;
        // More parameters may follow the element: Map's `mapIndexed { |k, v, i|
        // … }` spreads the entry across `k, v` and takes the index last
        // (kexhq/kex#667). Typed only by count, the block matched nothing and
        // its call went undecided.
        std::size_t spreadAcross = 0;
        if (!hintParams.empty() && lam->params.size() > hintParams.size()) {
            const auto element = resolve(hintParams[0]);
            const auto across = lam->params.size() - hintParams.size() + 1;
            if (auto* tuple = std::get_if<TupleType>(&element->kind);
                tuple && tuple->elements.size() == across) {
                spreadAcross = across;
                spreadHints = tuple->elements;
                spreadHints.insert(spreadHints.end(), hintParams.begin() + 1, hintParams.end());
            } else if (
                std::holds_alternative<UnknownType>(element->kind) ||
                std::holds_alternative<TypeVar>(element->kind)) {
                // The element is not known yet (a Map's, through Enumerable):
                // the leading parameters stay untyped, as they were, but the
                // block keeps the shape it was expected to have.
                spreadAcross = across;
                spreadHints.assign(across, element);
                spreadHints.insert(spreadHints.end(), hintParams.begin() + 1, hintParams.end());
            }
        }
        pushScope();
        const auto frame = enterBlock(*lam);
        std::vector<TypePtr> paramTypes;
        std::unordered_map<std::string, TypePtr> genericVars;
        for (size_t i = 0; i < lam->params.size(); i++) {
            TypePtr pt;
            if (lam->params[i].type) {
                pt = resolveTypeExpr(**lam->params[i].type, genericVars);
            } else if (i < spreadHints.size()) {
                auto hint = resolve(spreadHints[i]);
                // A type variable the function's own signature writes (`X` in
                // `combine(a: X, b: X)`) is one fixed type here, as good a hint
                // as a concrete one. Replaced by a fresh variable, `[a].reduce(b)
                // { |x, y| x + y }` gave `+` no `X` to refuse, though `a + b`
                // was (kexhq/kex#777).
                // A written `Any` (an element of `[Any]`) is the top type, which
                // the block must narrow before use (decision 7), not an unknown
                // its body may settle.
                const auto rigid = typeVariableId(hint);
                const auto* unknown = std::get_if<UnknownType>(&hint->kind);
                if ((!std::holds_alternative<TypeVar>(hint->kind) ||
                     (rigid && m_rigidVars.contains(*rigid))) &&
                    (!unknown || unknown->written)) {
                    pt = hint;
                } else {
                    pt = freshTypeVar();
                }
            } else {
                pt = freshTypeVar();
            }
            paramTypes.push_back(pt);
            if (lam->params[i].name != "_") {
                defineVar(
                    lam->params[i].name, pt,
                    {false, false, lam->params[i].location.line, lam->params[i].location.column});
                if (m_recordsNames && lam->params[i].location.line > 0) {
                    m_bindingSites.emplace_back(lam->params[i].name, lam->params[i].location);
                }
                // Recorded for tooling like any other binding. A LambdaParam
                // carries no location of its own, so the block's own position
                // is the anchor and the name is found from there — without
                // this, hovering `x` in `{ |x| … }` answered nothing while a
                // use of it answered fine.
                m_patternBindings.push_back(
                    {lam->params[i].name,
                     lam->params[i].location.line > 0 ? lam->params[i].location
                                                      : blockExpr.location,
                     pt});
            }
        }
        m_blockDepth++;
        BlockTries blockTries(m_clauseTries, m_clauseTriesDepth, m_blockDepth);
        TypePtr bodyType;
        const auto bound = bodyBindings();
        if (lam->collection) {
            TypePtr element = freshTypeVar();
            bool haveElement = false;
            for (const auto& item : lam->body) {
                if (!item) {
                    continue;
                }
                TypePtr itemType;
                if (const auto* spread = std::get_if<ast::SpreadExpr>(&item->kind)) {
                    auto spreadType = resolve(inferExpr(*spread->inner));
                    if (auto* list = std::get_if<ListType>(&spreadType->kind)) {
                        itemType = list->element;
                    } else {
                        error(
                            diag::Code::CollectionSpreadNotList, item->location,
                            {{"type", typeToString(spreadType)}});
                        itemType = Type::unknown();
                    }
                } else if (const auto* guarded = std::get_if<ast::TrailingIf>(&item->kind)) {
                    checkCondition(*guarded->condition, diag::Code::CollectionGuardNotBool);
                    itemType = inferExpr(*guarded->expr);
                } else {
                    itemType = inferExpr(*item);
                }
                if (!haveElement) {
                    element = itemType;
                    haveElement = true;
                } else if (
                    !argMatchesParam(itemType, element) && !argMatchesParam(element, itemType)) {
                    typeMismatch(item->location, resolve(element), resolve(itemType));
                }
            }
            bodyType = Type::list(resolve(element));
        } else {
            bodyType = inferBody(lam->body);
        }
        if (lam->rescue) {
            checkRescue(*lam->rescue, &bound, {}, &blockTries.tries, true);
        }
        m_blockDepth--;
        auto resultType = resolve(bodyType);
        if (lam->returnAnnotation) {
            auto declared = resolveTypeExpr(**lam->returnAnnotation, genericVars);
            if (!std::holds_alternative<UnknownType>(resultType->kind) &&
                !std::holds_alternative<TypeVar>(resultType->kind) &&
                !argMatchesParam(resultType, declared)) {
                typeMismatch(blockExpr.location, declared, resultType);
            }
            resultType = declared;
        }
        resultType = blockFailingResult(*lam, blockTries.tries, resultType);
        popScope();
        // Outwardly a block spreading the element takes what it was expected
        // to: the element whole, then the rest. Under its written shape
        // `pairs.map { |_, n| … }` never said what `map` answers, so its result
        // was taken for any type (kexhq/kex#1454).
        if (spreadAcross > 0) {
            std::vector<TypePtr> outward{hintParams[0]};
            outward.insert(outward.end(), paramTypes.begin() + spreadAcross, paramTypes.end());
            return Type::func(std::move(outward), resultType);
        }
        return Type::func(std::move(paramTypes), resultType);
    }
    // A bare `~f` passed where a function is expected: check it against the
    // hinted param types, so `words.filter(~even?)` reports the element-type
    // mismatch rather than inferring fresh vars that unify with anything.
    // Only plain unqualified captures — an operator or a `~Mod.fn` name isn't
    // resolvable through checkCall here, and partial applications already
    // carry their own arg types.
    if (auto* ce = std::get_if<ast::CurryExpr>(&blockExpr.kind);
        ce && ce->argGroups.empty() && !ce->isOperator && ce->module.empty() &&
        !hintParams.empty()) {
        std::vector<TypePtr> paramTypes;
        for (const auto& h : hintParams) {
            auto pt = resolve(h);
            paramTypes.push_back(
                (std::holds_alternative<TypeVar>(pt->kind) ||
                 std::holds_alternative<UnknownType>(pt->kind))
                    ? freshTypeVar()
                    : pt);
        }
        // A name no function, make function, trait or record field has is
        // reported as the capture written alone is: passed as an argument,
        // `either(~toString, …)` checked clean and failed at run time.
        if (m_importedInterfaces && std::islower(static_cast<unsigned char>(ce->name.front())) &&
            !lookupVar(ce->name) && !bareNameDeclared(ce->name) &&
            !m_receiverSignatures.contains(ce->name) &&
            !m_importedInterfaces->receiverFunctions.count(ce->name) &&
            importedCandidateSignatures(ce->name).empty() && !captureNameKnown(ce->name)) {
            reportUndefined(UndefinedKind::Function, ce->name, blockExpr.location);
            return Type::func(std::move(paramTypes), Type::unknown());
        }
        std::vector<Signature> visible;
        std::set<std::string> hidden;
        const auto* reached = reachableFreeFunctions(ce->name, false, visible, hidden);
        const auto candidates = reached ? *reached : importedCandidateSignatures(ce->name);
        // Only a record field of the name, taken from a value that has no
        // fields at all (a sum type, a number, a list...): the read fails
        // whatever record declares the field. `.mapError(~reason)` on a
        // Result whose error is a sum type checked clean, BEAM read the
        // variant's payload in the field's place, and the walker found no
        // function `reason` (kexhq/kex#1598). Anything that may be a record,
        // one compiled apart included, is left to the read itself.
        if (candidates.empty() && !m_receiverSignatures.contains(ce->name) &&
            paramTypes.size() == 1 && someRecordHasField(ce->name)) {
            const auto receiver = expandTypeAliases(resolve(paramTypes.front()));
            const auto& kind = receiver->kind;
            const bool fieldless =
                !adtNameOfType(receiver).empty() || std::holds_alternative<PrimitiveType>(kind) ||
                std::holds_alternative<SizedIntType>(kind) ||
                std::holds_alternative<SizedFloatType>(kind) ||
                std::holds_alternative<ListType>(kind) || std::holds_alternative<MapType>(kind) ||
                std::holds_alternative<TupleType>(kind) || std::holds_alternative<FuncType>(kind);
            if (fieldless) {
                error(
                    diag::Code::UndefinedFunctionFor, blockExpr.location,
                    {{"name", ce->name}, {"receiver", typeToString(receiver)}});
                return Type::func(std::move(paramTypes), Type::unknown());
            }
        }
        auto resultType = checkCall(
            ce->name, paramTypes, blockExpr.location,
            /*isDotCall=*/false);
        decideCapture(blockExpr, *ce);
        // The function it names, as the capture case below records it: the
        // one reached with this many parameters (#640).
        {
            for (const auto& signature : candidates) {
                if (signature.params.size() == paramTypes.size()) {
                    m_captureSignatures[&blockExpr] = signature;
                    break;
                }
            }
        }
        return Type::func(std::move(paramTypes), resolve(resultType));
    }
    // A qualified capture is the call it names, made with what it is passed:
    // `~String.upperCase` is `x.upperCase` on a String `x`, `~Mod.fn` is
    // `Mod.fn(x)`. Typed by nothing, `[1, 2].map(~String.upperCase)` was left
    // to run time while String's and Char's overloads disagreed.
    if (auto* ce = std::get_if<ast::CurryExpr>(&blockExpr.kind);
        ce && ce->argGroups.empty() && !ce->isOperator && !ce->module.empty()) {
        // What it decides on its own, as written alone.
        const auto reported = m_diagnostics ? m_diagnostics->size() : 0;
        const auto captured = inferExpr(blockExpr);
        // A requirement with no receiver (`~Optional.wrap`) is typed by what
        // it calls; there is no receiver for the hinted parameter to be.
        if (m_ownerCaptureCalls.count(&blockExpr)) {
            return captured;
        }
        // One naming nothing is reported as that, once.
        if (hintParams.empty() || (m_diagnostics && m_diagnostics->size() > reported)) {
            return captured;
        }
        std::vector<TypePtr> paramTypes;
        for (const auto& hint : hintParams) {
            const auto passed = resolve(hint);
            paramTypes.push_back(isOpenType(passed) ? freshTypeVar() : passed);
        }
        // A function of the module the type names comes first, as the capture
        // case below picks it: `~Binary.fromHex` is `Binary.fromHex(text)`, a
        // String in, not a function of a Binary receiver.
        const auto qualified =
            kex::mangle::qualify(resolveModulePath(ce->module, ce->name), ce->name);
        const bool ofModule =
            m_userSignatures.count(qualified) || !importedCandidateSignatures(qualified).empty();
        const bool ofType = !ofModule && namesKnownType(ce->module);
        // A type's own function takes a value of that type, whichever other
        // type has a function of the name.
        if (const auto owner = ofType ? typeNamed(ce->module, blockExpr.location) : nullptr;
            owner && !containsOpenType(paramTypes.front()) &&
            !argMatchesParam(paramTypes.front(), owner)) {
            error(
                diag::Code::NoOverloadArgumentMismatch, blockExpr.location,
                {{"name", ce->module + "." + ce->name},
                 {"index", "1"},
                 {"expected", typeToString(owner)},
                 {"actual", typeToString(paramTypes.front())},
                 {"signatures", ""}});
            return Type::func(std::move(paramTypes), Type::unknown());
        }
        const auto result =
            ofType ? checkCall(ce->name, paramTypes, blockExpr.location, /*isDotCall=*/true)
                   : checkCall(
                         ofModule ? qualified : kex::mangle::qualify(ce->module, ce->name),
                         paramTypes, blockExpr.location,
                         /*isDotCall=*/false);
        // The form it names is the one taking what it is passed: written
        // alone, `~Lookup.find` recorded the first form declared, and BEAM
        // built a function of that form's arity (kexhq/kex#1302).
        if (ofModule) {
            const auto candidates = m_userSignatures.count(qualified)
                                        ? m_userSignatures.at(qualified)
                                        : importedCandidateSignatures(qualified);
            const Signature* chosen = nullptr;
            for (const auto& signature : candidates) {
                if (signature.params.size() != paramTypes.size()) {
                    continue;
                }
                bool fits = true;
                for (std::size_t i = 0; i < paramTypes.size() && fits; ++i) {
                    const auto passed = resolve(paramTypes[i]);
                    fits = containsOpenType(passed) || argMatchesParam(passed, signature.params[i]);
                }
                if (!chosen || fits) {
                    chosen = &signature;
                }
                if (fits) {
                    break;
                }
            }
            if (chosen) {
                m_captureSignatures[&blockExpr] = *chosen;
            }
        }
        // Passed where a function of several parameters is expected, the call
        // it stands for takes the rest as arguments: `reduce(0,
        // ~Integer.combine)` is `__capture.combine(__capture1)` (kexhq/kex#909).
        if (ofType && paramTypes.size() > 1) {
            decideCaptureAsCall(
                blockExpr, *ce, paramTypes.front(),
                std::vector<TypePtr>(paramTypes.begin() + 1, paramTypes.end()));
        }
        return Type::func(std::move(paramTypes), resolve(result));
    }
    // `&.function(args)`: the lambda it means.
    if (auto* sl = std::get_if<ast::ShorthandLambda>(&blockExpr.kind)) {
        auto type = inferBlock(*sl->lambda, hintParams);
        m_typeMap[sl->lambda.get()] = type;
        return type;
    }
    // BlockExpr (no param list) — infer body for side effects, stay permissive.
    inferExpr(blockExpr);
    return Type::unknown();
}

auto TypeChecker::typeOf(const ast::Expr* expr) const -> TypePtr {
    auto it = m_typeMap.find(expr);
    return it != m_typeMap.end() ? it->second : nullptr;
}

auto TypeChecker::typeMap() const -> const std::unordered_map<const ast::Expr*, TypePtr>& {
    return m_typeMap;
}

auto TypeChecker::assignmentTargetTypeOf(const ast::Expr* expr) const -> TypePtr {
    auto it = m_assignmentTargetTypes.find(expr);
    return it != m_assignmentTargetTypes.end() ? it->second : nullptr;
}

auto TypeChecker::functionSignatures(const ast::FunctionDef* function) const
    -> const std::vector<Signature>* {
    auto it = m_functionSignatures.find(function);
    return it == m_functionSignatures.end() ? nullptr : &it->second;
}

auto TypeChecker::resolvedCalls() const
    -> const std::unordered_map<const ast::DotCall*, ResolvedCallTarget>& {
    return m_resolvedCalls;
}

auto TypeChecker::checkCondition(const ast::Expr& condition, diag::Code code) -> void {
    const auto resolved = resolve(inferExpr(condition));
    if (const auto* variable = std::get_if<TypeVar>(&resolved->kind)) {
        unifyVar(variable->id, Type::boolean());
        return;
    }
    // A written `Any` is not a Bool, as no other non-Bool is (decision 7): an
    // unknown the checker could not infer is the only one let through.
    const auto* unknown = std::get_if<UnknownType>(&resolved->kind);
    if ((unknown && !unknown->written) || typesEqual(resolved, Type::boolean())) {
        return;
    }
    error(code, condition.location, {{"type", typeToString(resolved)}});
}

auto TypeChecker::calledFieldSignature(
    const std::string& name, const std::vector<TypePtr>& argTypes)
    -> std::optional<std::pair<Signature, std::string>> {
    const auto receiver = argTypes.empty() ? nullptr : resolve(argTypes.front());
    const auto* named = receiver ? std::get_if<NamedType>(&receiver->kind) : nullptr;
    if (!named) {
        return std::nullopt;
    }
    const auto record = findRecordFields(*named);
    if (record == m_recordFields.end()) {
        return std::nullopt;
    }
    const auto field = record->second.find(name);
    if (field == record->second.end()) {
        return std::nullopt;
    }
    // `A -> B -> C` called with two arguments takes both.
    Signature signature;
    signature.name = name;
    signature.params.push_back(receiver);
    auto type = resolve(substituteInterfaceGenerics(field->second, named->typeArgs));
    while (signature.params.size() < argTypes.size()) {
        const auto* function = std::get_if<FuncType>(&type->kind);
        if (!function) {
            break;
        }
        signature.params.insert(
            signature.params.end(), function->params.begin(), function->params.end());
        type = resolve(function->result);
    }
    if (signature.params.size() == 1) {
        return std::nullopt;
    }
    signature.result = type;
    return std::pair{std::move(signature), resolveRecordName(named->name)};
}

auto TypeChecker::expectedBlockHints(const ast::Expr& expr) -> std::vector<TypePtr> {
    if (!m_branchExpectation || !writtenFunction(expr)) {
        return {};
    }
    const auto expected = resolve(std::exchange(m_branchExpectation, nullptr));
    const auto* function = std::get_if<FuncType>(&expected->kind);
    const auto* lambda = std::get_if<ast::Lambda>(&expr.kind);
    // A block of another shape is reported where its type is compared.
    if (!function || function->params.empty() ||
        (lambda && lambda->params.size() != function->params.size())) {
        return {};
    }
    std::vector<TypePtr> hints;
    for (const auto& param : function->params) {
        const auto taken = resolve(param);
        hints.push_back(containsOpenType(taken) ? freshTypeVar() : taken);
    }
    return hints;
}

auto TypeChecker::inferHolding(const ast::Expr& expr, const TypePtr& expected) -> TypePtr {
    if (!expected || !holdsFunction(expr) || isUndetermined(resolve(expected))) {
        return inferExpr(expr);
    }
    const auto outer = std::exchange(m_branchExpectation, expandTypeAliases(resolve(expected)));
    auto type = inferExpr(expr);
    m_branchExpectation = outer;
    return type;
}

auto TypeChecker::expectedPayload(
    const std::string& name,
    const std::string& scope,
    std::size_t i,
    std::size_t count,
    const TypePtr& expected) -> TypePtr {
    const auto* info = kex::startsUppercase(name) ? constructorInfo(name, scope) : nullptr;
    if (!info || info->payloadTypes.size() != count || i >= count) {
        return nullptr;
    }
    const int slot = i < info->slots.size() ? info->slots[i] : -1;
    const auto payload = slot >= 0 ? Type::genericLetter(-(slot + 1)) : declaredPayload(*info, i);
    if (!payload || !expected) {
        return payload;
    }
    // `Just(…)` where an `Integer?` is wanted holds an Integer.
    const auto whole = resolve(expected);
    if (const auto* optional = std::get_if<OptionalType>(&whole->kind);
        optional && info->adt == kex::names::kOptionalType) {
        return substituteInterfaceGenerics(payload, {optional->inner});
    }
    if (const auto* named = std::get_if<NamedType>(&whole->kind);
        named && named->name == info->adt) {
        return substituteInterfaceGenerics(payload, named->typeArgs);
    }
    return payload;
}

auto TypeChecker::refuseConditionalAssignments(const ast::Expr& expr) -> void {
    std::string where;
    std::vector<const ast::ExprPtr*> parts;
    if (const auto* binary = std::get_if<ast::BinaryOp>(&expr.kind);
        binary && (binary->op == TokenType::AmpAmp || binary->op == TokenType::PipePipe)) {
        where = binary->op == TokenType::AmpAmp ? "on the right of `&&`" : "on the right of `||`";
        parts.push_back(&binary->right);
    } else if (const auto* branches = std::get_if<ast::ThenElseExpr>(&expr.kind)) {
        where = "in a branch of `then ... else`";
        parts.push_back(&branches->thenExpr);
        parts.push_back(&branches->elseExpr);
    }
    std::function<void(const ast::ExprPtr&)> visit = [&](const ast::ExprPtr& operand) {
        const auto* assignment = std::get_if<ast::AssignExpr>(&operand->kind);
        if (assignment && m_conditionalAssignments.insert(operand.get()).second) {
            error(
                diag::Code::ConditionalAssignment, operand->location,
                {{"name", assignment->name}, {"where", where}});
        }
        ast::forEachOperand(*operand, visit);
    };
    for (const auto* part : parts) {
        if (*part) {
            visit(*part);
        }
    }
}

auto TypeChecker::refuseBindingsAsValues(const ast::Expr& expr) -> void {
    const auto refuse = [this](const ast::ExprPtr& operand) {
        if (!operand) {
            return;
        }
        std::string keyword;
        const ast::Pattern* pattern = nullptr;
        if (const auto* let = std::get_if<ast::LetExpr>(&operand->kind)) {
            keyword = "let";
            pattern = let->pattern.get();
        } else if (const auto* var = std::get_if<ast::VarExpr>(&operand->kind)) {
            keyword = "var";
            pattern = var->pattern.get();
        } else {
            return;
        }
        const auto* named = pattern ? std::get_if<ast::VarPattern>(&pattern->kind) : nullptr;
        error(
            diag::Code::BindingAsValue, operand->location,
            {{"keyword", keyword}, {"name", named ? named->name : "it"}});
    };
    ast::forEachOperand(expr, refuse);
    if (const auto* branches = std::get_if<ast::ThenElseExpr>(&expr.kind)) {
        refuse(branches->thenExpr);
        refuse(branches->elseExpr);
    }
}

auto TypeChecker::decideConstructor(
    const ast::Expr& expr, const TypePtr& built, const std::string& name) -> const NamedType* {
    const auto* adt = std::get_if<NamedType>(&resolve(built)->kind);
    m_decidedCalls[&expr] = {CallKind::Constructor, adt ? adt->name : name};
    return adt;
}

auto TypeChecker::inferExpr(const ast::Expr& expr) -> TypePtr {
    if (outOfStack(expr.location)) {
        return Type::unknown();
    }
    if (m_recordsNames) {
        recordNames(expr);
    }
    // An assignment among this node's operands is an expression with the
    // value assigned (`parent.send(total = total + i)`); one standing as a
    // statement stays Void, so a branch ending in one joins as before
    // (kexhq/kex#614).
    ast::forEachOperand(expr, [this](const ast::ExprPtr& operand) {
        if (std::holds_alternative<ast::AssignExpr>(operand->kind)) {
            m_valueAssignments.insert(operand.get());
        }
    });
    refuseConditionalAssignments(expr);
    refuseBindingsAsValues(expr);
    // A block or a capture where a function is expected (a typed `let`, a
    // declared result, a record field) takes its parameters from it, as one
    // passed as an argument does: `let f: String -> Integer = { |s| s + 1 }`
    // adds 1 to a String.
    if (const auto hints = expectedBlockHints(expr); !hints.empty()) {
        auto type = inferBlock(expr, hints);
        m_typeMap[&expr] = type;
        return type;
    }
    auto result =
        std::visit([&](const auto& node) -> TypePtr { return inferKind(expr, node); }, expr.kind);
    // `s.pop!` rebinds `s` to what `pop` returns, so that has to be a value
    // `s` can hold: a Stack's `pop` answers an Optional pair, and the next use
    // of `s` failed at run time on both backends.
    if (const auto* call = std::get_if<ast::DotCall>(&expr.kind);
        call && call->mutating && call->receiver && result) {
        if (const auto* ident = std::get_if<ast::Identifier>(&call->receiver->kind)) {
            const auto* binding = bindingOf(ident->name);
            const auto held = binding && binding->isVar ? lookupVar(ident->name) : nullptr;
            const auto answered = resolve(result);
            if (held) {
                fixEmptyVar(held, answered);
            }
            if (held && !containsOpenType(resolve(held)) && !containsOpenType(answered) &&
                !argMatchesParam(answered, resolve(held))) {
                error(
                    diag::Code::BangResultNotReceiverType, expr.location,
                    {{"name", call->name},
                     {"variable", ident->name},
                     {"actual", typeToString(answered)},
                     {"expected", typeToString(resolve(held))}});
            }
        }
    }
    result = narrowIntegerPow(expr, result);
    m_typeMap[&expr] = result;
    warnDivisionByZero(expr);
    return result;
}

auto TypeChecker::narrowIntegerPow(const ast::Expr& expr, const TypePtr& result) -> TypePtr {
    const auto* call = std::get_if<ast::DotCall>(&expr.kind);
    if (!result || !call || call->name != "pow" || call->args.size() != 1 ||
        !call->namedArgs.empty() || call->block || !call->receiver) {
        return result;
    }
    const auto receiver = typeOf(call->receiver.get());
    const auto* primitive =
        receiver ? std::get_if<PrimitiveType>(&resolve(receiver)->kind) : nullptr;
    const auto* members = std::get_if<UnionType>(&resolve(result)->kind);
    if (!primitive || primitive->kind != PrimitiveType::Integer || !members ||
        members->members.size() != 2) {
        return result;
    }
    const auto exponent = constantNumber(*call->args.front());
    if (!exponent || exponent->floating) {
        return result;
    }
    const auto isInteger = [](const TypePtr& type) {
        const auto* member = std::get_if<PrimitiveType>(&type->kind);
        return member && member->kind == PrimitiveType::Integer;
    };
    const auto integer = std::ranges::find_if(members->members, isInteger);
    if (integer == members->members.end()) {
        return result;
    }
    if (exponent->integer >= 0) {
        return *integer;
    }
    return members->members[integer == members->members.begin() ? 1 : 0];
}

auto TypeChecker::constantNumber(const ast::Expr& expr) const -> std::optional<ConstantNumber> {
    if (const auto* literal = std::get_if<ast::IntLiteral>(&expr.kind)) {
        std::string_view digits = literal->value;
        int base = 10;
        if (digits.size() > 2 && digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X')) {
            digits.remove_prefix(2);
            base = 16;
        }
        std::int64_t value = 0;
        const auto [end, failure] =
            std::from_chars(digits.data(), digits.data() + digits.size(), value, base);
        if (failure != std::errc{} || end != digits.data() + digits.size()) {
            return std::nullopt;
        }
        // An integer literal a Float takes is a float (decision 2).
        if (m_floatLiterals.contains(&expr)) {
            return ConstantNumber{true, 0, static_cast<double>(value)};
        }
        return ConstantNumber{false, value, 0.0};
    }
    if (const auto* literal = std::get_if<ast::FloatLiteral>(&expr.kind)) {
        char* end = nullptr;
        const double value = std::strtod(literal->value.c_str(), &end);
        if (end != literal->value.c_str() + literal->value.size() || !std::isfinite(value)) {
            return std::nullopt;
        }
        return ConstantNumber{true, 0, value};
    }
    if (const auto* name = std::get_if<ast::Identifier>(&expr.kind)) {
        const auto* binding = bindingOf(name->name);
        return binding && !binding->isVar ? binding->constant : std::nullopt;
    }
    if (const auto* name = std::get_if<ast::UpperIdentifier>(&expr.kind)) {
        const auto* binding = bindingOf(name->name);
        return binding && !binding->isVar ? binding->constant : std::nullopt;
    }
    if (const auto* unary = std::get_if<ast::UnaryOp>(&expr.kind)) {
        if (unary->op != TokenType::Minus || !unary->operand) {
            return std::nullopt;
        }
        auto operand = constantNumber(*unary->operand);
        if (!operand) {
            return std::nullopt;
        }
        if (operand->floating) {
            operand->real = -operand->real;
        } else if (__builtin_sub_overflow(std::int64_t{0}, operand->integer, &operand->integer)) {
            return std::nullopt;
        }
        return operand;
    }
    const auto* binary = std::get_if<ast::BinaryOp>(&expr.kind);
    if (!binary || !binary->left || !binary->right ||
        (binary->op != TokenType::Plus && binary->op != TokenType::Minus &&
         binary->op != TokenType::Star)) {
        return std::nullopt;
    }
    const auto left = constantNumber(*binary->left);
    const auto right = left ? constantNumber(*binary->right) : std::nullopt;
    // Mixed operands are a different question (the numeric tower); only
    // two of a kind fold.
    if (!left || !right || left->floating != right->floating) {
        return std::nullopt;
    }
    ConstantNumber folded{left->floating, 0, 0.0};
    if (folded.floating) {
        folded.real = binary->op == TokenType::Plus    ? left->real + right->real
                      : binary->op == TokenType::Minus ? left->real - right->real
                                                       : left->real * right->real;
        return std::isfinite(folded.real) ? std::optional{folded} : std::nullopt;
    }
    const bool overflow =
        binary->op == TokenType::Plus
            ? __builtin_add_overflow(left->integer, right->integer, &folded.integer)
        : binary->op == TokenType::Minus
            ? __builtin_sub_overflow(left->integer, right->integer, &folded.integer)
            : __builtin_mul_overflow(left->integer, right->integer, &folded.integer);
    return overflow ? std::nullopt : std::optional{folded};
}

auto TypeChecker::warnDivisionByZero(const ast::Expr& expr) -> void {
    if (!m_diagnostics) {
        return;
    }
    const auto typeOf = [&](const ast::Expr* operand) -> TypePtr {
        const auto found = operand ? m_typeMap.find(operand) : m_typeMap.end();
        return found == m_typeMap.end() ? nullptr : resolve(found->second);
    };
    const auto divisorIsZero = [&](const ast::Expr* divisor) {
        const auto value = divisor ? constantNumber(*divisor) : std::nullopt;
        return value && value->zero();
    };
    // Only the built-in operation: a type of the program may give `/` a
    // meaning of its own, 0 included.
    const auto builtinNumber = [&](const TypePtr& type, bool open) {
        return type && (isNumericType(type) || (open && isUndetermined(type)));
    };
    if (const auto* binary = std::get_if<ast::BinaryOp>(&expr.kind)) {
        if ((binary->op != TokenType::Slash && binary->op != TokenType::Percent) ||
            !divisorIsZero(binary->right.get()) ||
            !builtinNumber(typeOf(binary->left.get()), /*open=*/true) ||
            !builtinNumber(typeOf(binary->right.get()), /*open=*/false)) {
            return;
        }
        warning(
            diag::Code::DivisionByConstantZero, expr.location,
            {{"operator", binary->op == TokenType::Slash ? "/" : "%"}});
        return;
    }
    // Integer's own `div`, `modulo` and `divmod` (src/stdlib/integer.kex).
    const auto* call = std::get_if<ast::DotCall>(&expr.kind);
    if (!call || (call->name != "div" && call->name != "modulo" && call->name != "divmod") ||
        call->args.size() != 1 || !call->namedArgs.empty() || call->block ||
        !divisorIsZero(call->args.front().get())) {
        return;
    }
    const auto receiver = typeOf(call->receiver.get());
    const auto* primitive = receiver ? std::get_if<PrimitiveType>(&receiver->kind) : nullptr;
    if (!primitive || primitive->kind != PrimitiveType::Integer) {
        return;
    }
    warning(diag::Code::DivisionByConstantZero, expr.location, {{"operator", call->name}});
}

auto TypeChecker::wrapDefaultedOptionals(
    const std::vector<Signature>& candidates,
    std::vector<TypePtr>& argTypes,
    const std::vector<const ast::Expr*>& slots) -> void {
    if (slots.size() != argTypes.size()) {
        return;
    }
    // What a `T?` holds; null for any other type.
    const auto heldBy = [](const TypePtr& type) -> TypePtr {
        if (const auto* optional = std::get_if<OptionalType>(&type->kind)) {
            return optional->inner;
        }
        if (const auto* named = std::get_if<NamedType>(&type->kind);
            named && named->name == names::kOptionalType && named->typeArgs.size() == 1) {
            return named->typeArgs.front();
        }
        return nullptr;
    };
    for (std::size_t i = 0; i < argTypes.size(); ++i) {
        // A block, or a defaulted parameter the call leaves out, is no plain value.
        if (!slots[i] || !argTypes[i]) {
            continue;
        }
        const auto argument = resolve(argTypes[i]);
        // Only a value known not to be an Optional already: `None`, a `T?`
        // or one not yet known is passed as it is.
        const auto* named = std::get_if<NamedType>(&argument->kind);
        if (!isConcreteValue(argument) || containsTypeVariable(argument) || heldBy(argument) ||
            (named && named->name == kex::names::kNoneConstructor)) {
            continue;
        }
        // Every candidate this call may reach takes a defaulted `T?` here
        // that this value is a `T` of, and does not take the value itself.
        bool any = false;
        bool every = true;
        TypePtr wrapped = argTypes[i];
        for (const auto& candidate : candidates) {
            const auto required = candidate.requiredParams.value_or(candidate.params.size());
            if (argTypes.size() < required || argTypes.size() > candidate.params.size()) {
                continue;
            }
            const auto param = resolve(candidate.params[i]);
            const auto held = heldBy(param);
            // A literal is one as what it is written for: `1` for a `Float?`.
            const bool literal =
                held && !argMatchesParam(argTypes[i], held) && literalCoercesTo(*slots[i], held);
            if (i < required || !held || argMatchesParam(argTypes[i], param) ||
                (!literal && !argMatchesParam(argTypes[i], held))) {
                every = false;
                break;
            }
            if (literal) {
                wrapped = held;
            }
            any = true;
        }
        if (any && every) {
            argTypes[i] = Type::optional(wrapped);
            m_justArguments.insert(slots[i]);
        }
    }
}

auto TypeChecker::inferBinaryOp(
    TokenType op,
    const TypePtr& left,
    const TypePtr& right,
    SourceLocation loc,
    const ast::Expr* rightExpr) -> TypePtr {
    // Type predicates used both in the TypeVar bail-out and the concrete section.
    auto isString = [](const TypePtr& t) {
        auto* prim = std::get_if<PrimitiveType>(&t->kind);
        return prim && prim->kind == PrimitiveType::String;
    };
    auto isChar = [](const TypePtr& t) {
        auto* prim = std::get_if<PrimitiveType>(&t->kind);
        return prim && prim->kind == PrimitiveType::Char;
    };
    const auto isNumeric = isNumericType;

    // Resolve TypeVars through the substitution map — a prior operation in the
    // same body may have already constrained them (e.g. `n - 1` constrains n
    // to Number before `n == 0` is checked).
    auto lhs = resolve(left);
    auto rhs = resolve(right);

    // Arithmetic on a union works only if it works on every member: `x + 1`
    // for `x: Integer | String` adds a String whenever x holds one. Each
    // pairing is typed by the rules below and answers into a union, so a
    // member that cannot take part is reported as itself ("cannot add String
    // and Integer"). It was accepted whole, and failed at run time
    // (kexhq/kex#1237). Comparison checks its members separately below.
    // A member with no built-in operator, an Optional or a record, has only
    // the one its own type declares, which the operator's own check (before
    // this one) never sees inside a union: `Integer - (Integer? | Integer)`
    // is refused as `1 - Just(2)` is. One a member's type declares leaves
    // the result to the value.
    if (op == TokenType::Plus || op == TokenType::Minus || op == TokenType::Star ||
        op == TokenType::Slash || op == TokenType::Percent || op == TokenType::Caret) {
        const auto* leftUnion = std::get_if<UnionType>(&lhs->kind);
        const auto* rightUnion = std::get_if<UnionType>(&rhs->kind);
        if ((leftUnion || rightUnion) && !containsOpenType(lhs) && !containsOpenType(rhs)) {
            const auto membersOf = [](const TypePtr& type) {
                const auto* members = std::get_if<UnionType>(&type->kind);
                return members ? members->members : std::vector<TypePtr>{type};
            };
            const auto symbol = std::string(tokenTypeName(op));
            const auto declares = [&](const TypePtr& type) {
                return !operatorOverloadsFor(type, symbol, importedCandidates(symbol, type))
                            .empty() ||
                       traitDeclaresOperator(type, symbol);
            };
            TypePtr result;
            bool declared = false;
            for (const auto& leftMember : membersOf(lhs)) {
                for (const auto& rightMember : membersOf(rhs)) {
                    if (lacksBuiltinOperator(leftMember, symbol) ||
                        lacksBuiltinOperator(rightMember, symbol)) {
                        if (declares(leftMember) || declares(rightMember)) {
                            declared = true;
                            continue;
                        }
                        error(
                            diag::Code::OperatorNotDefined, loc,
                            {{"operator", symbol},
                             {"left", typeToString(leftMember)},
                             {"right", typeToString(rightMember)}});
                        return Type::unknown();
                    }
                    const auto each = inferBinaryOp(op, leftMember, rightMember, loc, rightExpr);
                    if (std::holds_alternative<UnknownType>(resolve(each)->kind)) {
                        return Type::unknown(); // reported for that pairing
                    }
                    result = result ? unionOf(result, each) : each;
                }
            }
            return declared || !result ? Type::unknown() : result;
        }
    }

    // A type variable the function's own signature writes stands for every
    // type, and no operator but equality is defined for every type: `a + 1`
    // on `a: A` decided that `A` is a number (kexhq/kex#644).
    // A written `Any` is the top type (decision 7): the same holds of it.
    if (op != TokenType::EqEq && op != TokenType::NotEq) {
        for (const auto& operand : {lhs, rhs}) {
            if (const auto id = typeVariableId(operand); id && m_rigidVars.contains(*id)) {
                error(
                    diag::Code::NotDefinedForEveryType, loc,
                    {{"name", std::string(tokenTypeName(op))}, {"type", m_rigidVars.at(*id)}});

                return Type::unknown();
            }
            if (const auto* unknown = std::get_if<UnknownType>(&operand->kind);
                unknown && unknown->written) {
                error(diag::Code::AnyNotNarrowed, loc, {{"name", std::string(tokenTypeName(op))}});
                return Type::unknown();
            }
        }
    }

    {
        auto lhsIsVar = std::holds_alternative<TypeVar>(lhs->kind);
        auto rhsIsVar = std::holds_alternative<TypeVar>(rhs->kind);
        auto lhsIsUnk = std::holds_alternative<UnknownType>(lhs->kind);
        auto rhsIsUnk = std::holds_alternative<UnknownType>(rhs->kind);

        if (lhsIsVar || rhsIsVar || lhsIsUnk || rhsIsUnk) {
            // The id of an inference variable, or -1 for anything else (a
            // generic letter included, which is no unknown to bind).
            auto varId = [](const TypePtr& t) -> int {
                if (auto* tv = std::get_if<TypeVar>(&t->kind); tv && isInferenceVariable(*tv)) {
                    return tv->id;
                }
                return -1;
            };
            auto isConcrete = [](const TypePtr& t) {
                return !std::holds_alternative<TypeVar>(t->kind) &&
                       !std::holds_alternative<UnknownType>(t->kind);
            };

            switch (op) {
                // -, *, /, %, ^: both operands must be Number.
                case TokenType::Minus:
                case TokenType::Star:
                case TokenType::Slash:
                case TokenType::Percent:
                case TokenType::Caret: {
                    // `%` is Integer remainder only (#889): an operand still open is
                    // an Integer, so `let safeDiv(a, b) = Ok(a % b)` called with Floats
                    // is refused at the call rather than failing when run (found by
                    // `make fuzz-metamorphic`).
                    auto nc = op == TokenType::Percent ? Type::integer()
                                                       : Type::constrained("N", "Number");
                    if (int id = varId(lhs); id >= 0) {
                        unifyVar(id, nc);
                    }
                    if (int id = varId(rhs); id >= 0) {
                        unifyVar(id, nc);
                    }
                    if (isConcrete(lhs)) {
                        return lhs;
                    }
                    // A left operand that is UNKNOWN (as opposed to a type
                    // variable the substitution can still learn about) makes
                    // the right one no evidence at all: `3.meter ^ 2` is a
                    // Measure, and typing it as the exponent's Integer sent
                    // the following `.value` to Integer, where it became a
                    // bogus arity error against an unrelated prelude function.
                    if (lhsIsUnk) {
                        return Type::unknown();
                    }
                    if (isConcrete(rhs)) {
                        // An open left operand is a number or a type declaring
                        // the operator, so the right one is a number or what
                        // such an operator takes: with `done` open, `done -
                        // [item]` checked clean and then failed on both
                        // backends ("cannot subtract [?] and [Integer]").
                        const char* symbol = op == TokenType::Minus     ? "-"
                                             : op == TokenType::Star    ? "*"
                                             : op == TokenType::Slash   ? "/"
                                             : op == TokenType::Percent ? "%"
                                                                        : "^";
                        const auto takes = [&](const Signature& signature) {
                            return signature.params.size() >= 2 &&
                                   argMatchesParam(rhs, signature.params[1]);
                        };
                        bool overloaded = false;
                        if (const auto own = m_receiverSignatures.find(symbol);
                            own != m_receiverSignatures.end()) {
                            overloaded = std::ranges::any_of(own->second, takes);
                        }
                        if (!overloaded) {
                            for (const auto* function : importedCandidates(symbol)) {
                                overloaded = overloaded || takes(function->signature);
                            }
                        }
                        const auto* bound = std::get_if<ConstrainedType>(&rhs->kind);
                        const bool number = isNumeric(rhs) ||
                                            (bound && bound->traitName == kex::names::kNumberTrait);
                        // The bound the open operand now carries, by its name.
                        const auto openLeft = resolve(lhs);
                        const auto* leftBound = std::get_if<ConstrainedType>(&openLeft->kind);
                        const auto leftText =
                            leftBound ? leftBound->traitName : typeToString(openLeft);
                        if (!number && !overloaded) {
                            error(
                                diag::Code::OperatorNotDefined, loc,
                                {{"operator", symbol},
                                 {"left", leftText},
                                 {"right", typeToString(rhs)}});
                            return Type::unknown();
                        }
                        return rhs;
                    }
                    return resolve(lhs);
                }
                // +: String/Char on one side → constrain TypeVar to String;
                //    numeric on one side → constrain TypeVar to Number.
                case TokenType::Plus: {
                    if (isConcrete(lhs) && (isString(lhs) || isChar(lhs))) {
                        if (int id = varId(rhs); id >= 0) {
                            unifyVar(id, Type::string());
                        }
                        return Type::string();
                    }
                    if (isConcrete(rhs) && (isString(rhs) || isChar(rhs))) {
                        if (int id = varId(lhs); id >= 0) {
                            unifyVar(id, Type::string());
                        }
                        return Type::string();
                    }
                    if (isConcrete(lhs) && isNumeric(lhs)) {
                        if (int id = varId(rhs); id >= 0) {
                            unifyVar(id, Type::constrained("N", "Number"));
                        }
                        return lhs;
                    }
                    if (isConcrete(rhs) && isNumeric(rhs)) {
                        if (int id = varId(lhs); id >= 0) {
                            unifyVar(id, Type::constrained("N", "Number"));
                        }
                        return rhs;
                    }
                    // With two unconstrained operands, `a + b` still proves
                    // that both operands and the result have one shared type.
                    // Keeping them independent leaked signatures such as
                    // `T7 -> T8 -> T7` for the ordinary generic `add`.
                    if (int lhsId = varId(lhs); lhsId >= 0) {
                        if (varId(rhs) >= 0) {
                            unifyVar(varId(rhs), lhs);
                        }
                        return resolve(Type::inferenceVariable(lhsId));
                    }
                    return lhs;
                }
                // Ordered comparisons: constrain TypeVar to the concrete side.
                case TokenType::LessThan:
                case TokenType::GreaterThan:
                case TokenType::LessEq:
                case TokenType::GreaterEq: {
                    if (int id = varId(lhs); id >= 0 && isConcrete(rhs)) {
                        unifyVar(id, rhs);
                    }
                    if (int id = varId(rhs); id >= 0 && isConcrete(lhs)) {
                        unifyVar(id, lhs);
                    }
                    return Type::boolean();
                }
                case TokenType::EqEq:
                case TokenType::NotEq: return Type::boolean();
                case TokenType::AmpAmp:
                case TokenType::PipePipe: {
                    if (int id = varId(lhs); id >= 0) {
                        unifyVar(id, Type::boolean());
                    }
                    if (int id = varId(rhs); id >= 0) {
                        unifyVar(id, Type::boolean());
                    }
                    return Type::boolean();
                }
                default: return lhs;
            }
        }
    }

    // A `Float` parameter is typed by the `Float` bound, not a concrete float.
    // Read as neither, `count * price` on `count: Integer, price: Float` fell to
    // `return lhs` and was typed Integer, and `count + price` was refused as
    // two different types, though arithmetic promotes (docs/language-spec.md
    // §23.6) and `3 * 2.5` between bindings is a Float (kexhq/kex#766).
    auto isFloat = [](const TypePtr& t) {
        if (const auto* bound = std::get_if<ConstrainedType>(&t->kind)) {
            return bound->traitName == kex::names::kFloatType;
        }
        return std::holds_alternative<SizedFloatType>(t->kind);
    };
    auto isIntegerLike = [](const TypePtr& t) {
        if (auto* prim = std::get_if<PrimitiveType>(&t->kind)) {
            return prim->kind == PrimitiveType::Integer;
        }
        return std::holds_alternative<SizedIntType>(t->kind);
    };
    auto isBool = [](const TypePtr& t) {
        auto* prim = std::get_if<PrimitiveType>(&t->kind);
        return prim && prim->kind == PrimitiveType::Bool;
    };

    bool leftIsString = isString(lhs), rightIsString = isString(rhs);
    bool leftIsFloat = isFloat(lhs), rightIsFloat = isFloat(rhs);
    bool leftIsInt = isIntegerLike(lhs), rightIsInt = isIntegerLike(rhs);
    // A `Number` bound (`x: Number`) meets the promotion table too. With a
    // Float it is a Float: `x * 2.5` was typed as `x`'s own type, so on an
    // Integer `x` it claimed an Integer that is 7.5 (the plan's §11, item 8).
    // With an Integer it stays the bound, the Integer adapting to it as a
    // literal does (decision 2).
    const auto isNumberBound = [](const TypePtr& t) {
        const auto* bound = std::get_if<ConstrainedType>(&t->kind);
        return bound && bound->traitName == kex::names::kNumberTrait;
    };
    const auto promoted = [&]() -> TypePtr {
        const bool leftNumber = leftIsInt || leftIsFloat || isNumberBound(lhs);
        const bool rightNumber = rightIsInt || rightIsFloat || isNumberBound(rhs);
        if (!leftNumber || !rightNumber) {
            return nullptr;
        }
        if (leftIsFloat || rightIsFloat) {
            return Type::float64();
        }
        if (isNumberBound(lhs) && rightIsInt) {
            return lhs;
        }
        if (leftIsInt && isNumberBound(rhs)) {
            return rhs;
        }
        return nullptr;
    };

    switch (op) {
        case TokenType::Plus:
            if (leftIsInt && rightIsInt) {
                return Type::integer();
            }
            if ((leftIsFloat || rightIsFloat) && (leftIsFloat || leftIsInt) &&
                (rightIsFloat || rightIsInt)) {
                return Type::float64();
            }
            if (auto number = promoted()) {
                return number;
            }
            if (leftIsString && rightIsString) {
                return Type::string();
            }
            // String + Char, Char + String, Char + Char — all produce String
            // (String = [Char], so appending a Char or two Chars is valid concatenation).
            if ((leftIsString || isChar(lhs)) && (rightIsString || isChar(rhs))) {
                return Type::string();
            }
            if (leftIsString || rightIsString) {
                error(
                    diag::Code::CannotAdd, loc,
                    {{"left", typeToString(lhs)}, {"right", typeToString(rhs)}});
                return Type::unknown();
            }
            // Nor does a Bool, Atom or Void add: `false + true` was typed as
            // a Bool, and both backends failed to add them.
            if (const auto nonNumber =
                    [&](const TypePtr& t) {
                        return std::holds_alternative<PrimitiveType>(t->kind) &&
                               !isNumericType(t) && !isChar(t);
                    };
                nonNumber(lhs) || nonNumber(rhs)) {
                error(
                    diag::Code::ArithmeticRequiresNumbers, loc,
                    {{"op", std::string(tokenTypeName(op))},
                     {"left", typeToString(lhs)},
                     {"right", typeToString(rhs)}});
                return Type::unknown();
            }
            if (!argMatchesParam(lhs, rhs) && !argMatchesParam(rhs, lhs)) {
                error(
                    diag::Code::PlusOperandsDiffer, loc,
                    {{"left", typeToString(lhs)}, {"right", typeToString(rhs)}});
                // Said once: a guess at the sum would be reported again where it goes.
                return Type::unknown();
            }
            return lhs;

        case TokenType::Minus:
        case TokenType::Star:
        case TokenType::Slash:
        case TokenType::Percent:
        case TokenType::Caret:
            if (leftIsInt && rightIsInt) {
                // An Integer to a negative Integer power is a Float on both
                // backends (`2 ^ -1` is 0.5), unlike `pow`, which answers a
                // Rational (decided 2026-12-04). A known exponent settles it;
                // one known only when run leaves both.
                if (op == TokenType::Caret) {
                    const auto exponent = rightExpr ? constantNumber(*rightExpr) : std::nullopt;
                    if (exponent && !exponent->floating) {
                        return exponent->integer < 0 ? Type::float64() : Type::integer();
                    }
                    return unionOf(Type::integer(), Type::float64());
                }
                return Type::integer();
            }
            // `%` is Integer remainder only: both backends refuse a Float
            // (the walker "modulo requires integers", BEAM `badarith`), so
            // `5.5 % 2.0` checked clean and failed when run (found by `make
            // fuzz-metamorphic`).
            // A `Number` may be a Float, so it is no Integer either:
            // `safeDiv : Number -> Number -> ...` doing `a % b` checked clean, and
            // failed when called with Floats.
            if (op == TokenType::Percent && (isNumberBound(lhs) || isNumberBound(rhs))) {
                error(
                    diag::Code::ModuloRequiresIntegers, loc,
                    {{"left", typeToString(lhs)}, {"right", typeToString(rhs)}});
                return Type::unknown();
            }
            if (op == TokenType::Percent && (leftIsFloat || rightIsFloat) &&
                (leftIsFloat || leftIsInt) && (rightIsFloat || rightIsInt)) {
                error(
                    diag::Code::ModuloRequiresIntegers, loc,
                    {{"left", typeToString(lhs)}, {"right", typeToString(rhs)}});
                return Type::unknown();
            }
            if ((leftIsFloat || rightIsFloat) && (leftIsFloat || leftIsInt) &&
                (rightIsFloat || rightIsInt)) {
                return Type::float64();
            }
            if (auto number = promoted()) {
                return number;
            }
            if (leftIsString || rightIsString) {
                error(diag::Code::ArithmeticOnString, loc);
                return Type::unknown();
            }
            // A Bool, Atom, Char or Void has no arithmetic either: `:kex - 7` and
            // `true * :kex` were typed as their left operand and failed on both
            // backends (found by `make fuzz-metamorphic`).
            if (const auto nonNumber =
                    [](const TypePtr& t) {
                        return std::holds_alternative<PrimitiveType>(t->kind) && !isNumericType(t);
                    };
                nonNumber(lhs) || nonNumber(rhs)) {
                error(
                    diag::Code::ArithmeticRequiresNumbers, loc,
                    {{"op", std::string(tokenTypeName(op))},
                     {"left", typeToString(lhs)},
                     {"right", typeToString(rhs)}});
                return Type::unknown();
            }
            return lhs;

        case TokenType::EqEq:
        case TokenType::NotEq: return Type::boolean();

        case TokenType::LessThan:
        case TokenType::GreaterThan:
        case TokenType::LessEq:
        case TokenType::GreaterEq:
            if (isBool(lhs)) {
                error(diag::Code::OrderingOnBool, loc);
            } else if (!isNumeric(lhs) || !isNumeric(rhs)) {
                // A value written as a trait is SOME type that implements it,
                // and the other side can be a different one: `ordered(x:
                // Comparable, y: Comparable) = x < y` accepted `ordered(7, "a")`,
                // which failed on both backends (found by `make
                // fuzz-metamorphic`). `A is Comparable` makes them one type.
                if (auto trait =
                        traitOnlyValue(lhs).empty() ? traitOnlyValue(rhs) : traitOnlyValue(lhs);
                    !trait.empty()) {
                    error(
                        diag::Code::TraitValueOperand, loc,
                        {{"operator", std::string(tokenTypeName(op))},
                         {"left", typeToString(lhs)},
                         {"right", typeToString(rhs)},
                         {"trait", trait}});
                    return Type::boolean();
                }
                // Two values of unrelated types have no order: `i > "kex"` was
                // accepted and failed on both backends with the message
                // reported here (found by `make fuzz-metamorphic`).
                // Each member of a union is compared on its own: an element
                // of `[1, 2, "kex"]` against `1` fitted, as one of its
                // members is an Integer, and the String failed the
                // comparison on both backends.
                if (unorderedPair(lhs, rhs)) {
                    error(
                        diag::Code::CannotCompare, loc,
                        {{"left", typeToString(lhs)}, {"right", typeToString(rhs)}});
                }
            }
            return Type::boolean();

        case TokenType::AmpAmp:
        case TokenType::PipePipe:
            if (!isBool(lhs)) {
                error(diag::Code::LogicalOperatorNotBool, loc, {{"type", typeToString(lhs)}});
            }
            if (!isBool(rhs)) {
                error(diag::Code::LogicalOperatorNotBool, loc, {{"type", typeToString(rhs)}});
            }
            return Type::boolean();

        default: return Type::unknown();
    }
}

// `Type.of(expr)` / `Type.returnedBy(fn)` written where a TYPE goes. The
// value-level forms answer at runtime from a recording made here; this one is
// resolved entirely at check time, because there is no value to fall back on.
// The type an expression NAMES, or null when it does not name one. A bare
// `Hello` is a type reference, not a value: it is exactly what `x.to(String)`
// already relies on. A CONSTRUCTOR is deliberately excluded — `World` is a
// value whose type is `Hello`.
auto TypeChecker::typeNameReference(const ast::Expr& expr) -> TypePtr {
    const auto* named = std::get_if<ast::UpperIdentifier>(&expr.kind);
    return named ? typeNamed(named->name, expr.location) : nullptr;
}

auto TypeChecker::typeValueOwner(const TypePtr& type) -> std::string {
    const auto resolved = resolve(type);
    const auto* record = resolved ? std::get_if<NamedType>(&resolved->kind) : nullptr;
    if (!record || record->name != kex::names::kTypeRecord || record->typeArgs.size() != 1) {
        return {};
    }
    const auto head = typeValueName(expandTypeAliases(resolve(record->typeArgs.front())));
    if (head.empty()) {
        return {};
    }
    auto owner = kex::mangle::typeValueOwner(head);
    m_typeValueOwners[owner] = head;
    return owner;
}

// The receiver a call of `function` on the type `written` names has, where a
// `make Type<X>` declares the function for that type: `Type<Point>`, and for
// `make Type<[A]>` a `Type<[?]>` whose element is the call's own. Null where
// none does. `make Type<T>` is every type's, and no type's own.
auto TypeChecker::typeValueReceiver(const TypePtr& written, const std::string& function)
    -> TypePtr {
    const auto type = expandTypeAliases(resolve(written));
    const auto open = [](const TypePtr& t) {
        return anyType(t, [](const TypePtr& part) {
            return std::holds_alternative<TypeVar>(part->kind) ||
                   std::holds_alternative<UnknownType>(part->kind);
        });
    };
    // By the name their type values carry: `A?` is one type however it is held.
    const auto sameHead = [&](const TypePtr& declared) {
        const auto own = typeValueName(declared);
        return !own.empty() && resolveRecordName(own) == resolveRecordName(typeValueName(type));
    };
    const auto onThisType = [&](const Signature& signature) -> TypePtr {
        if (signature.params.empty()) {
            return nullptr;
        }
        const auto* receiver = std::get_if<NamedType>(&resolve(signature.params.front())->kind);
        if (!receiver || receiver->name != kex::names::kTypeRecord ||
            receiver->typeArgs.size() != 1) {
            return nullptr;
        }
        const auto declared = expandTypeAliases(resolve(receiver->typeArgs.front()));
        if (!open(declared)) {
            return typesEqual(declared, type) ? Type::named(kex::names::kTypeRecord, {type})
                                              : nullptr;
        }
        if (!sameHead(declared)) {
            return nullptr;
        }
        const std::function<TypePtr(const TypePtr&)> fresh = [&](const TypePtr& part) -> TypePtr {
            if (!part || std::holds_alternative<TypeVar>(part->kind) ||
                std::holds_alternative<UnknownType>(part->kind)) {
                return freshTypeVar();
            }
            return mapTypeChildren(part, fresh);
        };
        return Type::named(kex::names::kTypeRecord, {fresh(declared)});
    };
    if (const auto own = m_receiverSignatures.find(function); own != m_receiverSignatures.end()) {
        for (const auto& signature : own->second) {
            if (auto receiver = onThisType(signature)) {
                return receiver;
            }
        }
    }
    for (const auto* candidate : importedCandidates(function)) {
        if (auto receiver = onThisType(candidate->signature)) {
            return receiver;
        }
    }
    return nullptr;
}

auto TypeChecker::aliasNameCall(
    const ast::Expr& expr, const ast::DotCall& call, const std::string& alias, const TypePtr& shape)
    -> TypePtr {
    // The values passed, the receiver first and a trailing block last, as
    // for a call through a letter.
    std::vector<const ast::Expr*> values;
    for (const auto& arg : call.args) {
        values.push_back(arg.get());
    }
    if (call.block) {
        values.push_back(call.block->get());
    }
    if (std::find(values.begin(), values.end(), nullptr) != values.end() ||
        !call.namedArgs.empty() || call.mutating) {
        return nullptr;
    }
    const auto needsContext = [&](const ast::Expr* value) {
        const auto* lambda = std::get_if<ast::Lambda>(&value->kind);
        return std::holds_alternative<ast::ShorthandLambda>(value->kind) || isBareCapture(value) ||
               (lambda && !lambda->params.empty());
    };
    // The receiver is a value, never a block.
    if (!values.empty() && needsContext(values.front())) {
        return nullptr;
    }
    const auto shown = typeToString(shape);
    diag::Args args{
        {"call", alias + "." + call.name},
        {"name", call.name},
        {"wanted",
         shown == alias ? "of type `" + alias + "`" : "of type `" + alias + "` (`" + shown + "`)"}};
    if (values.empty()) {
        error(diag::Code::TypeNameCallNoReceiver, expr.location, args);
        return Type::unknown();
    }
    // A block that takes parameters is typed from the function the call
    // chooses: a placeholder while it is chosen, then the block, its
    // parameters what that function passes it (`Row.map(xs) { |x| x + 1 }`).
    std::vector<TypePtr> argTypes;
    std::vector<std::size_t> blocks;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i > 0 && needsContext(values[i])) {
            argTypes.push_back(freshTypeVar());
            blocks.push_back(i);
        } else {
            argTypes.push_back(inferExpr(*values[i]));
        }
    }
    const auto first = resolve(argTypes.front());
    if (!isUndetermined(first) && !containsUnsolved(first) && !argMatchesParam(first, shape)) {
        args.push_back({"type", typeToString(first)});
        error(diag::Code::TypeNameCallReceiverMismatch, values.front()->location, args);
        return Type::unknown();
    }
    const auto result = decideCallOnFirstValue(expr, call.name, values, argTypes);
    for (const auto i : blocks) {
        std::vector<TypePtr> hints;
        if (const auto* function = std::get_if<FuncType>(&resolve(argTypes[i])->kind)) {
            hints = function->params;
        }
        unify(argTypes[i], inferBlock(*values[i], hints));
    }
    return result;
}

auto TypeChecker::typeNamed(const std::string& name, SourceLocation location) -> TypePtr {
    // A constructor is a value, not the name of a type: taken for one,
    // `Type.of(Public)` answered `Public` (kexhq/kex#505).
    if (!m_constructors.named(name).empty()) {
        return nullptr;
    }
    ast::TypeName typeName;
    typeName.parts = {name};
    ast::TypeExpr asType;
    asType.location = location;
    asType.kind = std::move(typeName);
    std::unordered_map<std::string, TypePtr> generics;
    // Not resolveTypeExpr: that records the annotation BY ADDRESS for
    // lowering and tooling, and this one is a temporary. Its key outlived
    // it, and the name index read a freed location (a language-server
    // crash on examples/json_parser.kex, and the browser REPL's
    // `/type List.first`, `List` being an alias).
    return resolveTemporaryType(asType, generics);
}

// A parameter written as a bare type name selects that type: the conversion
// protocol's `let to(String)` takes the type `String` itself, a `Type<String>`.
auto TypeChecker::typeSelectorParameter(const ast::Param& param) -> TypePtr {
    if (param.type || !param.pattern || !*param.pattern) {
        return nullptr;
    }
    const auto* selector = std::get_if<ast::ConstructorPattern>(&(*param.pattern)->kind);
    if (!selector || !selector->args.empty()) {
        return nullptr;
    }
    // A constructor is a value pattern, whatever imports it: `faults(Name, ...)`
    // with `using App.Models.User, only: [Name]` matches `UserDetail.Name`.
    if (!namesKnownType(selector->name) || nullaryConstructorType(selector->name)) {
        return nullptr;
    }
    auto named = typeNamed(selector->name, (*param.pattern)->location);
    if (!named || std::holds_alternative<UnknownType>(resolve(named)->kind)) {
        return nullptr;
    }
    return Type::named(kex::names::kTypeRecord, {named});
}

// What is wrong with `written.function(...)` as a namespace call, if anything:
// `written` names no module or type at all, or names a local module that has
// no member `function`. `resolved` is the same path after `using` expansion.
//
// Generous on purpose — a false error blocks a valid program. A path may mean
// a module through a `using ..., as:` alias, relative to an enclosing module
// (`Receipt` inside `Shop`), or through an `export` re-namespacing; it is fine
// when ANY module could be what it means (equal to it, inside it, or
// containing it: `Kex.VERSION.number` continues past its module), and when its
// root is anything else an uppercase name can be: a type, a constructor, a
// constant, a variable, a capability, a trait, or a syntax-level namespace.
// Only a module compiled in this unit is checked for the member, since only
// there is its whole source at hand.
auto TypeChecker::namespaceCallProblem(
    const std::string& written, const std::string& resolved, const std::string& function)
    -> std::optional<std::pair<diag::Code, diag::Args>> {
    const auto rootEnd = written.find('.');
    const auto root = written.substr(0, rootEnd);
    const auto tail = rootEnd == std::string::npos ? std::string{} : written.substr(rootEnd);

    // Each candidate with the enclosing scope it was spelled relative to: a
    // relative spelling only means something BELOW that scope — `UserService`
    // inside `App` is not "somewhere in App".
    struct Candidate {
        std::string path;
        std::size_t scope = 0;
    };
    std::vector<Candidate> candidates{{resolved, 0}};
    const auto addAliases = [&](const std::vector<ImportSelection>& imports) {
        for (const auto& import : imports) {
            if (import.alias && *import.alias == root) {
                candidates.push_back({import.module + tail, 0});
            }
        }
    };
    addAliases(m_declarationImports);
    for (const auto& scope : m_importScopeStack) {
        addAliases(scope);
    }
    for (auto scope = m_currentModulePath; !scope.empty();) {
        candidates.push_back({scope + "." + resolved, scope.size()});
        const auto dot = scope.rfind('.');
        if (dot == std::string::npos) {
            break;
        }
        scope.resize(dot);
    }

    std::size_t minimumModule = 0;
    const auto relatedTo = [&](const std::string& path, const std::string& module) {
        if (module.size() <= minimumModule) {
            return false;
        }
        return module == path || path.rfind(module + ".", 0) == 0 ||
               module.rfind(path + ".", 0) == 0;
    };
    // `export Prelude, only: [...]` re-namespaces a module under its parent;
    // its members are the original module's, so a path through one is left
    // alone rather than checked against the parent.
    // Only a path THROUGH one: `Shapes.Geometry.area`, not `Shapes.area`
    // beside `export Geometry`, which neither backend finds (kexhq/kex#792).
    const auto reexported = [&](const std::string& path) {
        return std::any_of(
            m_moduleReexports.begin(), m_moduleReexports.end(), [&](const auto& entry) {
                return path == entry.first || path.rfind(entry.first + ".", 0) == 0;
            });
    };
    const auto moduleKnown = [&](const std::string& path) {
        // Relative to an enclosing module (`Limits` in `P.User` as `P.Limits`)
        // one of another file is known only if its name reaches here: seen just
        // because some other module uses it, BEAM would not find it.
        const auto inReach = [&](const std::string& module) {
            return minimumModule == 0 || moduleNameReaches(module);
        };
        for (const auto& module : m_localModules) {
            if (relatedTo(path, module) && inReach(module)) {
                return true;
            }
        }
        for (const auto& module : m_importedModulePaths) {
            if (relatedTo(path, module) && inReach(module)) {
                return true;
            }
        }
        if (reexported(path)) {
            return true;
        }
        if (m_importedInterfaces) {
            for (const auto& [module, _] : m_importedInterfaces->modules) {
                if ((relatedTo(path, module) ||
                     (module.rfind("Kex.", 0) == 0 && relatedTo(path, module.substr(4)))) &&
                    inReach(module)) {
                    return true;
                }
            }
        }
        return false;
    };
    const auto match =
        std::find_if(candidates.begin(), candidates.end(), [&](const Candidate& candidate) {
            minimumModule = candidate.scope;
            const bool known = moduleKnown(candidate.path);
            minimumModule = 0;
            return known;
        });

    if (match == candidates.end()) {
        // An uppercase CONSTANT (`let NUMS = [...]`, `let EARLIEST_YEAR =
        // 1990`) is a zero-arity function, at the top level or in this module
        // or one enclosing it; a dot call on it (`NUMS.length`, the `show`
        // behind "${EARLIEST_YEAR}") has it as the root.
        const auto constantInScope = [&](const std::string& name) {
            if (m_userSignatures.count(name) ||
                m_scopedDeclaredSignatures.count(m_currentModulePath + "\n" + name)) {
                return true;
            }
            for (auto scope = m_currentModulePath; !scope.empty();) {
                if (m_userSignatures.count(kex::mangle::qualify(scope, name))) {
                    return true;
                }
                const auto dot = scope.rfind('.');
                if (dot == std::string::npos) {
                    break;
                }
                scope.resize(dot);
            }
            // Or one a `using` brings in from a module compiled on its own.
            if (m_importedInterfaces) {
                for (const auto& [module, interface] : m_importedInterfaces->modules) {
                    if (auto exported = interface.exports.find(name);
                        exported != interface.exports.end() &&
                        moduleMemberImported(module, name, /*bare=*/true)) {
                        return true;
                    }
                }
            }
            return false;
        };
        // A record the root names in reach: not one of an unimported module
        // that only the suffix guess finds (`Env` for `Mock.Env`, so
        // `Env.get` checked clean and was undefined at run time,
        // kexhq/kex#562).
        const bool recordInReach = [&] {
            const auto record = resolveRecordName(root);
            if (!m_recordFields.count(record)) {
                return false;
            }
            // A bare alias of an opt-in module's record (`Match` of
            // `Regex.Match`) is in reach only where a `using` loads it.
            if (record == root) {
                return unreachedImportedTypes(root).empty();
            }
            const auto module = kex::mangle::scopeOf(record);
            return withinModule(module) || moduleMemberImported(module, root);
        }();
        const bool rootIsSomething =
            root == names::kForeignRoot || root == names::kRuntimeRoot ||
            root == names::kThisType || isPrimitiveTypeName(root) || recordInReach ||
            m_adtVariants.count(root) || aliasNamed(root) ||
            // A module's constructor only where it is in reach: `Match` of
            // `Kex.AST.Expression`, with no `using Kex.AST`, let `Match.name`
            // check clean though neither backend has a `Match` there.
            !resolveConstructor(root).candidates.empty() || m_capabilities.count(root) ||
            m_traits.get(root) != nullptr || lookupVar(root) != nullptr || constantInScope(root) ||
            std::ranges::find(m_constructors.all(), root, &Constructor::module) !=
                m_constructors.all().end();
        if (rootIsSomething) {
            return std::nullopt;
        }
        // A module's last segment, where no `using` loads it: name the module.
        // Not past one of this program's own (`using Protocol, except:
        // [HTTP]` leaves `Protocol.HTTP` out on purpose).
        const auto suffix = "." + written;
        const bool localNamed =
            std::any_of(m_localModules.begin(), m_localModules.end(), [&](const auto& module) {
                return module == written || module.ends_with(suffix);
            });
        if (rootEnd == std::string::npos && m_importedInterfaces && !localNamed) {
            std::vector<std::string> unreached;
            for (const auto& [module, _] : m_importedInterfaces->modules) {
                if (module.ends_with(suffix) && !moduleNameReaches(module)) {
                    unreached.push_back(module);
                }
            }
            std::sort(unreached.begin(), unreached.end());
            if (unreached.size() == 1) {
                return std::pair{
                    diag::Code::UndefinedNameNotUsed,
                    diag::Args{
                        {"name", written}, {"module", kex::mangle::scopeOf(unreached.front())}}};
            }
            if (!unreached.empty()) {
                std::string owners;
                for (const auto& module : unreached) {
                    owners += (owners.empty() ? "`" : ", `") + module + "`";
                }
                return std::pair{
                    diag::Code::UndefinedNameNotVisible,
                    diag::Args{{"name", written}, {"owners", owners}}};
            }
            // No module of the name, but a type of an opt-in module's
            // (`Match.name`, `Match` of `Regex.Match`): which module has it.
            if (const auto types = unreachedImportedTypes(written); types.size() == 1) {
                return std::pair{
                    diag::Code::UndefinedConstructorOrTypeNotUsed,
                    diag::Args{{"name", written}, {"module", kex::mangle::scopeOf(types.front())}}};
            }
        }
        return std::pair{diag::Code::UnknownModule, diag::Args{{"module", written}}};
    }
    const auto& path = match->path;
    if (reexported(path)) {
        return std::nullopt;
    }

    // Past the deepest local module it names, the next segment must be
    // something that module holds: `Shop.Inner` is known only if `Shop`
    // declares `Inner`.
    std::string deepest;
    for (const auto& module : m_localModules) {
        if (path.rfind(module + ".", 0) == 0 && module.size() > deepest.size()) {
            deepest = module;
        }
    }
    // A nested module compiled on its own (`App.Views.Chat.Threads` beside
    // `App.Views.Chat`) is held there as well, through its interface.
    const auto holds = [&](const std::string& module) {
        return module == path || module.rfind(path + ".", 0) == 0;
    };
    const bool importedHere =
        m_importedInterfaces &&
        std::any_of(
            m_importedInterfaces->modules.begin(), m_importedInterfaces->modules.end(),
            [&](const auto& entry) { return holds(entry.first); });
    if (!deepest.empty() && !importedHere &&
        !std::any_of(m_localModules.begin(), m_localModules.end(), holds)) {
        const auto rest = path.substr(deepest.size() + 1);
        const auto next = rest.substr(0, rest.find('.'));
        // An uppercase module CONSTANT (`Console.RED`, which string
        // interpolation calls a function on) is held like a nested module.
        const bool held = !kex::startsUppercase(next) ||
                          m_userSignatures.count(kex::mangle::qualify(deepest, next)) ||
                          m_scopedDeclaredSignatures.count(deepest + "\n" + next) ||
                          m_recordFields.count(resolveRecordName(next)) ||
                          m_recordFields.count(deepest + "." + next) || m_adtVariants.count(next) ||
                          aliasNamed(next) || !resolveConstructor(next).candidates.empty() ||
                          m_constructors.inModule(deepest, next);
        // Or the type's own module holds it, which a `using` lets the module
        // be left out of: under `using Geo`, `Geo.ORIGIN` is `Geo.Geo.ORIGIN`.
        const auto heldThroughUsing = [&] {
            const auto holdsMember = [&](const ImportSelection& import) {
                if (import.alias || !m_localModules.contains(import.module + "." + root) ||
                    !moduleMemberImported(import.module, root)) {
                    return false;
                }
                const auto member = import.module + "." + written;
                return m_userSignatures.count(member) ||
                       m_scopedDeclaredSignatures.count(
                           kex::mangle::scopeOf(member) + "\n" + kex::mangle::memberOf(member)) ||
                       m_localModules.contains(member);
            };
            for (const auto& import : m_declarationImports) {
                if (holdsMember(import)) {
                    return true;
                }
            }
            for (const auto& scope : m_importScopeStack) {
                for (const auto& import : scope) {
                    if (holdsMember(import)) {
                        return true;
                    }
                }
            }
            return false;
        };
        if (!held && !heldThroughUsing()) {
            return std::pair{
                diag::Code::ModuleHasNoModule, diag::Args{{"module", deepest}, {"name", next}}};
        }
    }

    // A member of a module compiled here.
    if (!m_localModules.contains(path) || function.empty() ||
        !std::islower(static_cast<unsigned char>(function.front()))) {
        return std::nullopt;
    }
    if (m_importedInterfaces && m_importedInterfaces->modules.count(path)) {
        return std::nullopt;
    }
    // A module that also names a type in reach: the call is the type's. Not
    // one only the suffix guess finds: without `using Geo`, `Geo.of` is not
    // `Geo.Geo.of`, the same as for a stdlib module.
    if (moduleNamesType(path)) {
        const auto last = kex::mangle::memberOf(path);
        const auto record = resolveRecordName(last);
        const auto owner = kex::mangle::scopeOf(record);
        if (!m_recordFields.count(record) || record == last || withinModule(owner) ||
            moduleMemberImported(owner, last)) {
            return std::nullopt;
        }
    }
    if (m_userSignatures.count(kex::mangle::qualify(path, function)) ||
        m_scopedDeclaredSignatures.count(path + "\n" + function) ||
        m_localModules.contains(path + "." + function)) {
        return std::nullopt;
    }
    if (m_constructors.inModule(path, function)) {
        return std::nullopt;
    }
    std::vector<std::string> members;
    const auto prefix = path + std::string(kex::mangle::kSeparator);
    for (const auto& [name, _] : m_userSignatures) {
        if (name.rfind(prefix, 0) == 0) {
            members.push_back(name.substr(prefix.size()));
        }
    }
    std::sort(members.begin(), members.end());
    if (auto hint = closestName(function, members); !hint.empty()) {
        return std::pair{
            diag::Code::ModuleHasNoFunctionDidYouMean,
            diag::Args{{"module", written}, {"name", function}, {"hint", hint}}};
    }
    return std::pair{
        diag::Code::ModuleHasNoFunction, diag::Args{{"module", written}, {"name", function}}};
}

auto TypeChecker::moduleNamesType(const std::string& path) const -> bool {
    const auto last = kex::mangle::memberOf(path);
    return isPrimitiveTypeName(last) || m_recordFields.count(resolveRecordName(last)) ||
           m_recordFields.count(path) || m_adtVariants.count(last) || aliasNamed(last) ||
           aliasNamed(path);
}

// The single signature of the function an expression NAMES, or null when the
// expression is not a function name (or names an overload set).
auto TypeChecker::namedFunctionSignature(const ast::Expr& expr) -> const Signature* {
    std::string functionName;
    if (const auto* identifier = std::get_if<ast::Identifier>(&expr.kind)) {
        functionName = identifier->name;
    } else if (const auto* qualified = std::get_if<ast::DotCall>(&expr.kind);
               qualified && qualified->args.empty() && qualified->receiver &&
               !qualified->parenthesized) {
        if (auto module = ast::writtenModulePath(*qualified->receiver)) {
            functionName = kex::mangle::qualify(*module, qualified->name);
        }
    }
    if (functionName.empty()) {
        return nullptr;
    }
    // The reference names the function it found; it calls nothing.
    const auto named = [&](const Signature* signature) {
        if (std::holds_alternative<ast::DotCall>(expr.kind)) {
            m_decidedCalls[&expr] = {CallKind::FunctionReference, functionName};
        }
        return signature;
    };
    if (auto user = m_userSignatures.find(functionName);
        user != m_userSignatures.end() && user->second.size() == 1) {
        return named(&user->second.front());
    }
    m_importedSignatureCache = importedCandidateSignatures(functionName);
    if (m_importedSignatureCache.size() == 1) {
        return named(&m_importedSignatureCache.front());
    }
    return nullptr;
}

auto TypeChecker::declaredFunctionType(const std::string& name) -> TypePtr {
    // The function this name means where it is written: in the current module
    // or one enclosing it, else at the top level. One declaration, one clause,
    // every parameter and the result annotated.
    const ast::FunctionDef* function = nullptr;
    const auto unique = [&](const std::string& key) -> bool {
        const auto [first, last] = m_functionDeclarations.equal_range(key);
        if (first == last) {
            return false;
        }
        if (std::next(first) == last) {
            function = first->second;
        }
        return true;
    };
    bool found = false;
    for (auto scope = m_currentModulePath; !scope.empty() && !found;) {
        found = unique(kex::mangle::qualify(scope, name));
        const auto dot = scope.rfind('.');
        if (dot == std::string::npos) {
            break;
        }
        scope.resize(dot);
    }
    if (!found) {
        unique(name);
    }
    if (!function || ast::signatureClauses(*function).size() != 1) {
        return nullptr;
    }
    const auto& clause = *ast::signatureClauses(*function).front();
    if (!clause.returnAnnotation || !*clause.returnAnnotation) {
        return nullptr;
    }
    std::unordered_map<std::string, TypePtr> generics;
    std::vector<TypePtr> params;
    for (const auto& param : clause.params) {
        if (!param.type || !*param.type) {
            return nullptr;
        }
        params.push_back(resolveTypeExpr(**param.type, generics));
    }
    if (params.empty()) {
        return nullptr;
    }
    auto type = Type::func(std::move(params), resolveTypeExpr(**clause.returnAnnotation, generics));
    // A foul function's type says so: what is passed where it is expected
    // may perform effects (#640).
    std::get<FuncType>(type->kind).foul = function->isFoul;
    return type;
}

auto TypeChecker::resolveTypeQuery(const ast::TypeQuery& query) -> TypePtr {
    if (!query.argument) {
        return Type::unknown();
    }
    if (query.query == "of") {
        if (auto referenced = typeNameReference(*query.argument)) {
            return referenced;
        }
        // A function named here (`Type.of(handlerType)`) before its signature
        // is registered, as a computed alias is resolved: its written
        // annotations are its type. Inferred, it was Unknown.
        if (const auto* identifier = std::get_if<ast::Identifier>(&query.argument->kind)) {
            if (auto declared = declaredFunctionType(identifier->name)) {
                return declared;
            }
        }
        return resolve(inferExpr(*query.argument));
    }

    // returnedBy: the argument NAMES a function.
    std::string functionName;
    if (const auto* identifier = std::get_if<ast::Identifier>(&query.argument->kind)) {
        functionName = identifier->name;
    } else if (const auto* qualified = std::get_if<ast::DotCall>(&query.argument->kind);
               qualified && qualified->args.empty() && qualified->receiver) {
        if (auto module = ast::writtenModulePath(*qualified->receiver)) {
            functionName = kex::mangle::qualify(*module, qualified->name);
        }
    }

    std::vector<Signature> candidates;
    if (!functionName.empty()) {
        if (auto user = m_userSignatures.find(functionName); user != m_userSignatures.end()) {
            candidates = user->second;
        }
        if (candidates.empty()) {
            candidates = importedCandidateSignatures(functionName);
        }
    }
    if (candidates.empty()) {
        // A computed ALIAS resolves before signatures are registered (the
        // signatures may themselves name the alias), so fall back to the
        // declaration's own return annotation.
        // Overloads folded into one function count once per signature.
        std::size_t declaredSignatures = 0;
        const auto [first, last] = m_functionDeclarations.equal_range(functionName);
        for (auto it = first; it != last; ++it) {
            declaredSignatures += ast::signatureClauses(*it->second).size();
        }
        if (declaredSignatures > 1) {
            error(
                diag::Code::ReturnedByOverloaded, query.argument->location,
                {{"name", sourceName(functionName)}, {"signatures", ""}});
            return Type::unknown();
        }
        if (auto declaration = m_functionDeclarations.find(functionName);
            declaration != m_functionDeclarations.end()) {
            const auto* function = declaration->second;
            if (!function->clauses.empty() && function->clauses.front().returnAnnotation) {
                std::unordered_map<std::string, TypePtr> generics;
                return resolveTypeExpr(**function->clauses.front().returnAnnotation, generics);
            }
            error(
                diag::Code::ReturnedByUndeclaredReturn, query.argument->location,
                {{"name", sourceName(functionName)}});
            return Type::unknown();
        }
        error(diag::Code::ReturnedByNeedsName, query.argument->location);
        return Type::unknown();
    }
    if (candidates.size() > 1) {
        std::string signatures;
        for (const auto& candidate : candidates) {
            signatures += "\n\n" + displaySignature(functionName, candidate);
        }
        error(
            diag::Code::ReturnedByOverloaded, query.argument->location,
            {{"name", sourceName(functionName)}, {"signatures", signatures}});

        return Type::unknown();
    }
    return candidates.front().result;
}

// The type a `let`/`var` annotation declares, after checking the initializer
// against it. Null when there is no annotation.
auto TypeChecker::declaredBindingType(
    const std::optional<ast::TypeExprPtr>& annotation,
    const TypePtr& valueType,
    SourceLocation loc,
    const ast::Expr* value) -> TypePtr {
    if (!annotation || !*annotation) {
        return nullptr;
    }
    std::unordered_map<std::string, TypePtr> generics;
    auto declared = resolveTypeExpr(**annotation, generics);
    if (!declared) {
        return nullptr;
    }
    auto actual = resolve(valueType);
    // `let handler: Handler = ~home` may name a foul function (#640).
    noteCaptureFlow(value, declared);
    // A gradual initializer (`?`, a type variable) is accepted: pinning it
    // down is exactly what the annotation is for. `This` — the trait
    // placeholder — has no substitution mechanism yet and leaks out of trait
    // default functions as a literal type name, so it is treated the same way
    // (checkCall bails on it for the same reason).
    const bool unsubstitutedThis = isThisPlaceholder(actual);
    if (deferIfPending(actual, declared, loc)) {
        return declared;
    }
    // `let x: Tuplex = (5, 11)`: a tuple written out under a distinct type's
    // annotation is that type, as `(5, 11).as(Tuplex)` would make it, when
    // the backing type admits it. Only a literal: a tuple computed elsewhere
    // still converts with `.as`, so a distinct type is never entered by
    // accident.
    if (value && std::holds_alternative<ast::TupleExpr>(value->kind)) {
        if (const auto backing = distinctBacking(declared);
            backing && !typesEqual(backing, declared) && argMatchesParam(actual, backing)) {
            return declared;
        }
    }
    // Reported at the initializer, with the annotation the expected type came
    // from as a second place (kexhq/kex#657).
    const auto mismatch = [&](const TypePtr& found) {
        typeMismatch(value ? value->location : loc, declared, found);
        labelLast(
            "this has type " + typeToString(found), (*annotation)->location,
            "expected because of this annotation");
    };
    if (value && literalOutsideSet(*value, declared)) {
        mismatch(Type::atom(std::get<ast::AtomLiteral>(value->kind).name));
        return declared;
    }
    if (value) {
        settleLiterals(*value, declared);
    }
    if (value && literalCoercesTo(*value, declared)) {
        return declared;
    }
    // A distinct type bound as a trait it implements itself: a later call
    // dispatches on the value, which is its backing (§14 item 4).
    if (const auto trait = distinctTraitClash(actual, declared); !trait.empty()) {
        mismatch(actual);
        return declared;
    }
    // A written `Any` is no gradual value: it is the top type, and a binding
    // declared narrower takes it only through a type pattern (decision 7).
    const auto* unknown = std::get_if<UnknownType>(&actual->kind);
    if ((!unknown || unknown->written) && !std::holds_alternative<TypeVar>(actual->kind) &&
        !unsubstitutedThis && !argMatchesParam(actual, declared)) {
        mismatch(actual);
    } else if (!unsubstitutedThis) {
        // Accepted: what the value leaves open is the declared type's (HM):
        // `let xs: [Integer] = []` makes the empty list's element an Integer.
        unify(actual, declared, /*bindRight=*/false);
        // `let alpha: Binary = BEAM.wxImage.getAlpha(image)`.
        adoptForeignResult(value, declared);
    }
    return declared;
}

void TypeChecker::adoptForeignResult(const ast::Expr* value, const TypePtr& expected) {
    if (!value || !expected) {
        return;
    }
    const auto decided = m_decidedCalls.find(value);
    if (decided == m_decidedCalls.end() || decided->second.kind != CallKind::Foreign) {
        return;
    }
    const auto type = resolve(expected);
    // `let planes: [Binary] = BEAM...`: only the value as a whole is
    // converted, so a wrapped type inside it would hold the raw Erlang value
    // and fail at its first use.
    if (!foreignWrapperTag(type)) {
        TypePtr nested;
        anyType(type, [&](const TypePtr& t) {
            if (foreignWrapperTag(t)) {
                nested = t;
                return true;
            }
            return false;
        });
        if (nested) {
            if (m_nestedForeignReported.insert(value).second) {
                error(
                    diag::Code::ForeignResultNestsWrapped, value->location,
                    {{"type", typeToString(type)}, {"wrapped", typeToString(nested)}});
            }
            return;
        }
    }
    // Only a type the place settles: a generic parameter's or `This` says
    // nothing about what the Erlang value is.
    if (containsOpenType(type) || isThisPlaceholder(type)) {
        return;
    }
    m_typeMap[value] = type;
}

// The type a standalone `name : T` declaration gives a top-level constant,
// after checking its definition against it.
auto TypeChecker::declaredConstantType(
    const std::string& name, const TypePtr& valueType, SourceLocation loc, const ast::Expr* value)
    -> TypePtr {
    auto declared = m_userSignatures.find(name);
    if (declared == m_userSignatures.end() || declared->second.size() != 1) {
        return nullptr;
    }
    const auto& signature = declared->second.front();
    if (!signature.params.empty() || !signature.result) {
        return nullptr;
    }
    auto actual = resolve(valueType);
    const bool unsubstitutedThis = isThisPlaceholder(actual);
    if (deferIfPending(actual, signature.result, loc)) {
        return signature.result;
    }
    if (value) {
        settleLiterals(*value, signature.result);
        if (literalCoercesTo(*value, signature.result)) {
            return signature.result;
        }
    }
    if (!std::holds_alternative<UnknownType>(actual->kind) &&
        !std::holds_alternative<TypeVar>(actual->kind) && !unsubstitutedThis &&
        !argMatchesParam(actual, signature.result)) {
        typeMismatch(loc, signature.result, actual);
    } else if (!unsubstitutedThis) {
        unify(actual, signature.result, /*bindRight=*/false);
    }
    return signature.result;
}

auto TypeChecker::displayTypeOf(const ast::Expr* expr) const -> TypePtr {
    return widenForDisplay(typeOf(expr));
}

auto TypeChecker::displayBindingTypeOf(const ast::Pattern& pattern) const -> TypePtr {
    if (!std::holds_alternative<ast::VarPattern>(pattern.kind)) {
        return nullptr;
    }
    // Recorded at the name as written, the pattern's own location.
    const auto& at = pattern.location;
    for (const auto& binding : m_patternBindings) {
        const auto& where = binding.location;
        if (where.file == at.file && where.startOffset == at.startOffset &&
            where.endOffset == at.endOffset && where.line == at.line && where.column == at.column) {
            return widenForDisplay(binding.type);
        }
    }
    return nullptr;
}

auto TypeChecker::widenForDisplay(const TypePtr& shown) const -> TypePtr {
    std::function<TypePtr(const TypePtr&)> widen = [&](const TypePtr& type) -> TypePtr {
        if (!type) {
            return type;
        }
        auto widenAll = [&](std::vector<TypePtr> types) {
            for (auto& element : types) {
                element = widen(element);
            }
            return types;
        };
        if (auto* named = std::get_if<NamedType>(&type->kind)) {
            // A parameterized name is a type application, not a nullary ADT
            // constructor occurrence.  In particular, Process<Message> must
            // not widen through the unrelated prelude constructor `Process`
            // to its owning `Feature` ADT in editor-facing types.
            // A variant widens to its ADT.
            if (!named->variant.empty()) {
                return Type::named(named->name);
            }
            // Type ARGUMENTS are left alone: a phantom typestate parameter is
            // spelled with constructors too (`FileHandle<Write>`), and
            // widening those to their ADT (`FileHandle<WritePermission>`)
            // erases exactly the distinction the parameter exists to make.
            return type;
        }
        if (auto* list = std::get_if<ListType>(&type->kind)) {
            return Type::list(widen(list->element));
        }
        if (auto* optional = std::get_if<OptionalType>(&type->kind)) {
            return Type::optional(widen(optional->inner));
        }
        if (auto* map = std::get_if<MapType>(&type->kind)) {
            return Type::map(widen(map->key), widen(map->value));
        }
        if (auto* tuple = std::get_if<TupleType>(&type->kind)) {
            return Type::tuple(widenAll(tuple->elements));
        }
        return type;
    };
    return widen(shown);
}

auto TypeChecker::satisfiesTrait(const TypePtr& type, const std::string& traitName) const -> bool {
    if (m_traits.satisfies(type, traitName)) {
        return true;
    }
    // Tuples and lists order element by element, a shorter prefix first, on
    // both backends, so one is Comparable when its elements are: a list of
    // pairs still sorts once `sort` asks for Comparable (kexhq/kex#848).
    if (traitName == kex::names::kComparableTrait) {
        if (const auto* tuple = std::get_if<TupleType>(&type->kind)) {
            return !tuple->elements.empty() &&
                   std::all_of(
                       tuple->elements.begin(), tuple->elements.end(), [&](const TypePtr& e) {
                           return e && satisfiesTrait(resolve(e), traitName);
                       });
        }
        if (const auto* list = std::get_if<ListType>(&type->kind)) {
            return list->element && satisfiesTrait(resolve(list->element), traitName);
        }
    }
    // A nullary constructor's value type is the constructor name (`Dog`,
    // `Meter`), but the conformance is declared on the ADT that owns it
    // (`make Animal, implement: Speaker`). Lift to the owner and retry —
    // otherwise `describe(Dog)` rejects a value the trait plainly covers.
    auto* named = std::get_if<NamedType>(&type->kind);
    if (!named) {
        return false;
    }
    // A variant's conformance is its ADT's.
    if (!named->variant.empty()) {
        return m_traits.satisfies(Type::named(named->name), traitName);
    }
    return false;
}

namespace {

// Whether a trait's requirements use its type anywhere but as the receiver:
// Monoid's `combine :> This -> This` takes two values of it and `identity`
// answers one, so a union whose members each implement the trait does not
// (`[1, "a"]` combined an Integer with a String). Showable's `showValue`
// takes one value only, and a union of Showables shows each one.
auto needsOneType(const TraitDef& trait) -> bool {
    std::function<bool(const TypePtr&)> mentions = [&](const TypePtr& type) {
        if (!type) {
            return false;
        }
        if (isThisPlaceholder(type)) {
            return true;
        }
        bool found = false;
        forEachTypeChild(type, [&](const TypePtr& child) { found = found || mentions(child); });
        return found;
    };
    return std::any_of(
        trait.requiredFunctions.begin(), trait.requiredFunctions.end(), [&](const Signature& sig) {
            return mentions(sig.result) ||
                   std::any_of(sig.params.begin(), sig.params.end(), mentions);
        });
}

// An integer literal, or one negated: what a float target takes as a float.
auto integerLiteralOf(const ast::Expr& value) -> const ast::Expr* {
    if (std::holds_alternative<ast::IntLiteral>(value.kind)) {
        return &value;
    }
    const auto* negated = std::get_if<ast::UnaryOp>(&value.kind);
    if (negated && negated->op == TokenType::Minus && negated->operand &&
        std::holds_alternative<ast::IntLiteral>(negated->operand->kind)) {
        return negated->operand.get();
    }
    return nullptr;
}

// `[]`, `{}` or a constructor without values (`None`): its type is open, and
// it goes where any of that shape does.
auto holdsNothing(const ast::Expr& value) -> bool {
    if (const auto* list = std::get_if<ast::ListExpr>(&value.kind)) {
        return list->elements.empty() && !list->rest;
    }
    if (const auto* map = std::get_if<ast::MapExpr>(&value.kind)) {
        return map->entries.empty();
    }
    return std::holds_alternative<ast::UpperIdentifier>(value.kind);
}

// A float type: a sized float, or the `Float` bound.
auto isFloatTarget(const TypePtr& type) -> bool {
    if (const auto* bound = std::get_if<ConstrainedType>(&type->kind)) {
        return bound->traitName == kex::names::kFloatType;
    }
    return std::holds_alternative<SizedFloatType>(type->kind);
}

} // namespace

auto TypeChecker::maySpread(const TypePtr& type) const -> bool {
    const auto resolved = resolve(type);
    if (const auto* either = std::get_if<UnionType>(&resolved->kind)) {
        return std::all_of(
            either->members.begin(), either->members.end(),
            [&](const TypePtr& member) { return maySpread(member); });
    }
    if (const auto backing = distinctBacking(resolved); backing && backing != resolved) {
        return std::holds_alternative<ListType>(resolve(backing)->kind);
    }
    return isUndetermined(resolved) || std::holds_alternative<NeverType>(resolved->kind) ||
           std::holds_alternative<ListType>(resolved->kind);
}

auto TypeChecker::literalCoercesTo(const ast::Expr& value, const TypePtr& target) const -> bool {
    if (!target) {
        return false;
    }
    const auto resolved = resolve(target);
    // An integer literal is a Float where a Float is wanted: `let x: Float =
    // 1` (decision 2 of docs/typechecker-hm-plan.md). Recorded, for the
    // backends to emit a float, by noteFloatLiteral where the target is final.
    if (integerLiteralOf(value) && isFloatTarget(resolved)) {
        return true;
    }
    // A number literal is the sized number it is written for (§4.5 rule 2,
    // decision 7): `let b: UInt8 = 255`, `MAX : Float32` with a float literal.
    // Range is checked where the literal is checked against its type.
    {
        const ast::Expr* number = &value;
        if (const auto* negated = std::get_if<ast::UnaryOp>(&value.kind);
            negated && negated->operand) {
            number = negated->operand.get();
        }
        if (std::holds_alternative<ast::IntLiteral>(number->kind) &&
            std::holds_alternative<SizedIntType>(resolved->kind)) {
            return true;
        }
        if (std::holds_alternative<ast::FloatLiteral>(number->kind) &&
            std::holds_alternative<SizedFloatType>(resolved->kind)) {
            return true;
        }
    }
    // A value made of others goes where each of them would: `[1, 2.5]` as a
    // `[Float]`, `(1, "a")` as a `(UInt8, String)` (kexhq/kex#1609), `admin?
    // then id else ""` into a UserId field.
    //
    // A literal never enters a distinct type on its own: `show(42)` for a
    // `ParcelId` needs `42.as(ParcelId)`, or two ids backed by Integer could be
    // passed swapped (kexhq/kex#874).
    const auto parts = literalParts(value, resolved);
    if (!parts || parts->empty()) {
        return false;
    }
    return std::all_of(parts->begin(), parts->end(), [&](const auto& each) {
        const auto& [part, wanted] = each;
        // Not one part at a time into a bound that needs one type: `[1, "a"]`
        // as an `A is Monoid` list has an Integer and a String, each a Monoid,
        // and no one `A` to combine them as.
        if (const auto* bound = std::get_if<ConstrainedType>(&resolve(wanted)->kind)) {
            if (const auto* trait = m_traits.get(bound->traitName); trait && needsOneType(*trait)) {
                return false;
            }
        }
        if (literalCoercesTo(*part, wanted)) {
            return true;
        }
        const auto already = typeOf(part);
        return already && (isConcreteValue(resolve(already)) || holdsNothing(*part)) &&
               argMatchesParam(resolve(already), wanted);
    });
}

auto TypeChecker::literalParts(const ast::Expr& value, const TypePtr& target) const
    -> std::optional<std::vector<LiteralPart>> {
    std::vector<LiteralPart> parts;
    const auto resolved = resolve(target);
    if (const auto* choice = std::get_if<ast::ThenElseExpr>(&value.kind)) {
        if (!choice->thenExpr || !choice->elseExpr) {
            return std::nullopt;
        }
        parts.emplace_back(choice->thenExpr.get(), resolved);
        parts.emplace_back(choice->elseExpr.get(), resolved);
        return parts;
    }
    if (const auto* block = std::get_if<ast::BlockExpr>(&value.kind)) {
        if (block->body.empty() || !block->body.back()) {
            return std::nullopt;
        }
        parts.emplace_back(block->body.back().get(), resolved);
        return parts;
    }
    if (const auto* written = std::get_if<ast::ListExpr>(&value.kind)) {
        const auto* list = std::get_if<ListType>(&resolved->kind);
        if (!list || written->rest) {
            return std::nullopt;
        }
        for (const auto& element : written->elements) {
            if (!element) {
                return std::nullopt;
            }
            parts.emplace_back(element.get(), list->element);
        }
        return parts;
    }
    // Past a list, whose one element type every element is held to, a letter
    // may stand in several places (`(A, A)`), and each part taken alone would
    // give it a type of its own.
    const auto lettered = [](const TypePtr& type) {
        return anyType(type, [](const TypePtr& each) {
            return std::holds_alternative<TypeVar>(each->kind) ||
                   (std::holds_alternative<ConstrainedType>(each->kind) && !isFloatTarget(each));
        });
    };
    if (lettered(resolved)) {
        return std::nullopt;
    }
    if (const auto* written = std::get_if<ast::TupleExpr>(&value.kind)) {
        const auto* tuple = std::get_if<TupleType>(&resolved->kind);
        if (!tuple || tuple->elements.size() != written->elements.size()) {
            return std::nullopt;
        }
        for (std::size_t i = 0; i < written->elements.size(); ++i) {
            if (!written->elements[i]) {
                return std::nullopt;
            }
            parts.emplace_back(written->elements[i].get(), tuple->elements[i]);
        }
        return parts;
    }
    if (const auto* written = std::get_if<ast::MapExpr>(&value.kind)) {
        const auto* map = std::get_if<MapType>(&resolved->kind);
        if (!map) {
            return std::nullopt;
        }
        for (const auto& entry : written->entries) {
            if (!entry.value || (!entry.key && !entry.spread)) {
                return std::nullopt;
            }
            if (entry.spread) {
                parts.emplace_back(entry.value.get(), resolved);
                continue;
            }
            parts.emplace_back(entry.key.get(), map->key);
            parts.emplace_back(entry.value.get(), map->value);
        }
        return parts;
    }
    // `Just(1)` as a `Float?`, `Ok(1)` as a `Result<Float, String>`: the
    // values the type's own arguments are the types of. One whose type the
    // constructor declares is checked with the constructor.
    if (const auto* call = std::get_if<ast::FunctionCall>(&value.kind);
        call && call->namedArgs.empty() && !call->block && kex::startsUppercase(call->name)) {
        const auto* info = constructorInfo(call->name);
        if (!info || info->payloadTypes.size() != call->args.size()) {
            return std::nullopt;
        }
        std::vector<TypePtr> arguments;
        if (const auto* optional = std::get_if<OptionalType>(&resolved->kind);
            optional && info->adt == kex::names::kOptionalType) {
            arguments = {optional->inner};
        } else if (const auto* named = std::get_if<NamedType>(&resolved->kind);
                   named && named->name == info->adt) {
            arguments = named->typeArgs;
        } else {
            return std::nullopt;
        }
        for (std::size_t i = 0; i < call->args.size(); ++i) {
            const int slot = i < info->slots.size() ? info->slots[i] : -1;
            if (slot < 0) {
                if (!info->payloadTypes[i] || containsOpenType(info->payloadTypes[i])) {
                    return std::nullopt;
                }
                continue;
            }
            if (!call->args[i] || static_cast<std::size_t>(slot) >= arguments.size()) {
                return std::nullopt;
            }
            parts.emplace_back(call->args[i].get(), arguments[static_cast<std::size_t>(slot)]);
        }
        return parts;
    }
    return std::nullopt;
}

auto TypeChecker::argMatchesParam(const TypePtr& writtenArg, const TypePtr& writtenParam) const
    -> bool {
    // Each level resolved as it is compared: an unknown inside a list (`[T]`)
    // may be known by now, and left unresolved it matched any element type.
    // One known only by a bound (`n + 1` made it some Number) stays the
    // unknown it was, as before: a bound is no type to compare with.
    const auto known = [&](const TypePtr& written) -> TypePtr {
        if (!written || !std::holds_alternative<TypeVar>(written->kind)) {
            return written;
        }
        const auto resolved = resolve(written);
        return std::holds_alternative<ConstrainedType>(resolved->kind) ? written : resolved;
    };
    const auto argType = known(writtenArg);
    const auto paramType = known(writtenParam);
    // `Block<A…, R>` still spelled as a NAMED type is the block function type
    // it stands for; every resolver that knows it builds that. One spelling
    // reached a record field unconverted, and `Just({ DateTime.now() })` for
    // Mock.Clock's `onNow` was then rejected once `Just(…)` had a type.
    const auto asBlock = [](const TypePtr& type) -> TypePtr {
        const auto* named = std::get_if<NamedType>(&type->kind);
        if (!named || named->name != kex::names::kBlockType || named->typeArgs.empty()) {
            return nullptr;
        }
        std::vector<TypePtr> params(named->typeArgs.begin(), named->typeArgs.end() - 1);
        return Type::func(std::move(params), named->typeArgs.back(), true);
    };
    if (const auto block = asBlock(paramType)) {
        return argMatchesParam(argType, block);
    }
    if (const auto block = asBlock(argType)) {
        return argMatchesParam(block, paramType);
    }
    // An alias is the type it names wherever it is written: an imported
    // signature keeps `Duration?` as its module wrote it, and the alias
    // inside the optional met `Measure<Quantity.Time>` unexpanded. Distinct
    // types and records stay nominal, as expandTypeAliases keeps them.
    const auto expandedAlias = [&](const TypePtr& type) -> TypePtr {
        if (!aliasedType(type)) {
            return nullptr;
        }
        auto expanded = expandTypeAliases(type);
        return typesEqual(expanded, type) ? nullptr : expanded;
    };
    // A recursive alias (`type Value = Integer | [Value]`) expands to itself
    // again inside: comparing it with another value of it expanded both
    // without end, and the checker died of the stack. A pair already being
    // compared further up matches (coinductively, as recursive types do):
    // anything that does not is refused by the comparison in progress.
    const auto expandedParam = expandedAlias(paramType);
    const auto expandedArg = expandedParam ? nullptr : expandedAlias(argType);
    if (expandedParam || expandedArg) {
        const bool inProgress =
            std::ranges::any_of(m_aliasMatchesInProgress, [&](const auto& pair) {
                return typesEqual(pair.first, argType) && typesEqual(pair.second, paramType);
            });
        if (inProgress) {
            return true;
        }
        m_aliasMatchesInProgress.emplace_back(argType, paramType);
        struct Pop {
            std::vector<std::pair<TypePtr, TypePtr>>& pairs;
            ~Pop() {
                pairs.pop_back();
            }
        } pop{m_aliasMatchesInProgress};
        return expandedParam ? argMatchesParam(argType, expandedParam)
                             : argMatchesParam(expandedArg, paramType);
    }
    // A written `Any` is the top type (decision 7): passed on, it fits only a
    // parameter that takes any value (a variable, `Any`, a trait every value
    // has), never a concrete one until a type pattern narrows it (#764).
    // A distinct type held as a trait it implements itself: the run time
    // would find its backing's implementation instead (§14 item 4).
    if ((std::holds_alternative<ListType>(argType->kind) ||
         std::holds_alternative<OptionalType>(argType->kind)) &&
        !distinctTraitClash(argType, paramType).empty()) {
        return false;
    }
    if (const auto* top = std::get_if<UnknownType>(&argType->kind); top && top->written) {
        const auto param = resolve(paramType);
        return isUndetermined(param) || std::holds_alternative<ConstrainedType>(param->kind);
    }
    // A letter the function being checked writes (`x: A`) is one fixed type
    // in its body: it fits only itself, or what takes any type, and nothing
    // else fits it. Open, `x` passed for an `A?` and `then x else None` made
    // an optional nothing had wrapped.
    const auto rigidLetter = [&](const TypePtr& type) {
        const auto id = typeVariableId(resolve(type));
        return id && m_rigidVars.contains(*id) ? id : std::nullopt;
    };
    const auto takesAnyType = [&](const TypePtr& type) {
        const auto resolved = resolve(type);
        const auto id = typeVariableId(resolved);
        return (id && !m_rigidVars.contains(*id)) || isUndetermined(resolved) ||
               std::holds_alternative<ConstrainedType>(resolved->kind);
    };
    if (const auto letter = rigidLetter(argType)) {
        const auto param = resolve(paramType);
        if (rigidLetter(param) == letter || takesAnyType(param)) {
            return true;
        }
        if (const auto* members = std::get_if<UnionType>(&param->kind)) {
            return std::any_of(
                members->members.begin(), members->members.end(),
                [&](const TypePtr& member) { return argMatchesParam(argType, member); });
        }
        return false;
    }
    if (rigidLetter(paramType) && !takesAnyType(argType)) {
        return false;
    }
    auto isPermissive = [](const TypePtr& t) { return isUndetermined(t); };
    if (isPermissive(argType) || isPermissive(paramType)) {
        return true;
    }
    // An unknown constructor applied (`T0<Integer>`, a call's letter only its
    // result mentions) is as open as an unknown where no application is
    // expected: if nothing settles it, it is reported (reportUninferredLetters).
    if (const auto* app = std::get_if<TypeApp>(&argType->kind)) {
        if (const auto* head = std::get_if<TypeVar>(&resolve(app->head)->kind);
            head && isInferenceVariable(*head) && !applicationOf(paramType)) {
            return true;
        }
    }
    // A type applied to arguments, a variable as its head (`F<A>`, §8.2):
    // matched head to head, then argument by argument. A head still a
    // variable takes any constructor its bound allows; a known head names one.
    if (std::holds_alternative<TypeApp>(paramType->kind) ||
        std::holds_alternative<TypeApp>(argType->kind)) {
        auto param = applicationOf(paramType);
        auto arg = applicationOf(argType);
        if (param && arg) {
            arg = reshapedApplication(std::move(*arg), param->args.size());
            // An open head applied to fewer (`T0<Integer>` for a call's letter)
            // takes the expected type as the constructor its holes leave
            // (`Result<_, String>`).
            if (std::holds_alternative<TypeApp>(argType->kind) &&
                arg->args.size() < param->args.size()) {
                param = reshapedApplication(std::move(*param), arg->args.size());
            }
        }
        if (!param || !arg || param->args.size() != arg->args.size()) {
            return false;
        }
        const auto paramHead = resolve(param->head);
        const auto argHead = resolve(arg->head);
        bool heads = false;
        // The checked body's own letter (`M` in `inc(M is Monad => …)`'s body)
        // is one type the caller picks, not any that implements the bound:
        // only that letter is it (`m.into { |x| Just(x) }` is no M).
        const bool ownLetter =
            std::any_of(m_bodyTypeVars.begin(), m_bodyTypeVars.end(), [&](const auto& letter) {
                return resolve(letter.second) == paramHead;
            });
        if (const auto* bound = std::get_if<ConstrainedType>(&paramHead->kind)) {
            // An open argument head (a call's letter only its result mentions,
            // `pure(1)` as `T0<Integer>`) is whatever is expected, the body's
            // own letter too.
            heads = paramHead == argHead || std::holds_alternative<TypeVar>(argHead->kind) ||
                    (!ownLetter && satisfiesTrait(argHead, bound->traitName));
        } else if (
            std::holds_alternative<TypeVar>(paramHead->kind) ||
            std::holds_alternative<TypeVar>(argHead->kind)) {
            // Either head still open: a call's letter only its result
            // mentions (`pure(1)` as `T0<Integer>`) is whatever is expected.
            heads = true;
        } else {
            heads = typesEqual(paramHead, argHead);
        }
        if (!heads) {
            return false;
        }
        for (std::size_t i = 0; i < param->args.size(); ++i) {
            if (!argMatchesParam(arg->args[i], param->args[i])) {
                return false;
            }
        }
        return true;
    }
    // A distinct type goes where its backing type is expected — a `UserId`
    // to a `String` parameter, or to a text column's `==` — but never the
    // other way: a `String` still enters a `UserId` only through `.as`, and
    // one distinct type never stands for another.
    if (const auto backing = distinctBacking(argType);
        !typesEqual(backing, argType) && typesEqual(distinctBacking(paramType), paramType) &&
        argMatchesParam(backing, paramType)) {
        return true;
    }
    // Never is the bottom type — a Never-typed expression (never returns) is
    // compatible with any expected type.
    if (std::holds_alternative<NeverType>(argType->kind)) {
        return true;
    }
    // An intersection in expected position is a conjunction: the same actual
    // value must satisfy every member.
    if (auto* intersection = std::get_if<IntersectionType>(&paramType->kind)) {
        for (const auto& member : intersection->members) {
            if (!argMatchesParam(argType, member)) {
                return false;
            }
        }
        return true;
    }
    // An intersection value may be forgotten to any one of its components.
    if (auto* intersection = std::get_if<IntersectionType>(&argType->kind)) {
        for (const auto& member : intersection->members) {
            if (argMatchesParam(member, paramType)) {
                return true;
            }
        }
        return false;
    }
    // A union can flow to an expected type only when every possible member
    // can. This is the directional dual of the expected-union rule below.
    // A bound whose trait needs one type (`A is Monoid`) is not met by a
    // union of its implementers: `A.identity` and `combine` have no one type
    // to dispatch on.
    if (const auto* bound = std::get_if<ConstrainedType>(&paramType->kind);
        bound && std::holds_alternative<UnionType>(argType->kind)) {
        if (const auto* trait = m_traits.get(bound->traitName); trait && needsOneType(*trait)) {
            return false;
        }
    }
    if (auto* unionType = std::get_if<UnionType>(&argType->kind)) {
        for (const auto& member : unionType->members) {
            if (!argMatchesParam(member, paramType)) {
                return false;
            }
        }
        return true;
    }
    // Open structural records are record-only and use width compatibility.
    // Field types are deliberately invariant in the first slice.
    if (auto* required = std::get_if<RecordType>(&paramType->kind)) {
        auto fieldMatches = [&](const auto& available) {
            for (const auto& [name, expected] : required->fields) {
                auto found = available.find(name);
                if (found == available.end() || !typesEqual(found->second, expected)) {
                    return false;
                }
            }
            return true;
        };
        if (auto* named = std::get_if<NamedType>(&argType->kind)) {
            auto record = findRecordFields(*named);
            if (record == m_recordFields.end()) {
                return false;
            }
            std::unordered_map<std::string, TypePtr> fields;
            for (const auto& [name, fieldType] : record->second) {
                fields[name] = substituteInterfaceGenerics(fieldType, named->typeArgs);
            }
            return fieldMatches(fields);
        }
        if (auto* actual = std::get_if<RecordType>(&argType->kind)) {
            std::unordered_map<std::string, TypePtr> fields;
            for (const auto& [name, fieldType] : actual->fields) {
                fields[name] = fieldType;
            }
            return fieldMatches(fields);
        }
        return false;
    }
    if (auto* constrained = std::get_if<ConstrainedType>(&paramType->kind)) {
        return satisfiesTrait(argType, constrained->traitName);
    }
    // NamedType param that is itself a trait name: `Shape`, `Comparable`, etc.
    // Occurs when a heterogeneous list was widened to a trait element type and
    // then each element is checked against it, or when a trait-typed value is
    // passed to a ConstrainedType param that got resolved to NamedType.
    // argType matches if it implements that trait, or if argType IS that trait.
    // `make Tuple` names the whole family: a tuple's arity is part of its
    // type, so there is no single structural spelling for "any tuple" and the
    // receiver has to be matched by name. Without this a `Tuple` receiver
    // function never applied to an actual `(Integer, String)`.
    if (auto* paramNamed = std::get_if<NamedType>(&paramType->kind);
        paramNamed && paramNamed->name == kex::names::kTupleType && paramNamed->typeArgs.empty()) {
        return std::holds_alternative<TupleType>(argType->kind);
    }
    if (auto* paramNamed = std::get_if<NamedType>(&paramType->kind)) {
        if (m_traits.get(paramNamed->name)) {
            if (auto* argNamed = std::get_if<NamedType>(&argType->kind);
                argNamed && argNamed->name == paramNamed->name) {
                return true; // trait-typed value matches trait param
            }
            return satisfiesTrait(argType, paramNamed->name);
        }
    }
    // Sized ints/floats and arbitrary-precision Integer aren't distinguished
    // at runtime yet (IntValue is one int64_t, FloatValue one double — see
    // the type-system plan's Runtime representation section), so don't
    // hard-error on a width/precision distinction the runtime doesn't keep:
    // any two Integer-trait members are compatible with each other, and
    // likewise for Float. Integer-vs-Float itself stays a real mismatch —
    // that distinction *is* runtime-backed today.
    // A sized number is its own concrete type (decision 7): only a literal
    // adapts to one (rule 2). It widens without loss, a sized integer to an
    // `Integer` and a float to one at least as wide, but nothing narrows
    // silently: an `Integer` reaches a `Byte` through `.to(Byte)`.
    if (std::holds_alternative<SizedIntType>(argType->kind)) {
        if (const auto* wanted = std::get_if<PrimitiveType>(&paramType->kind);
            wanted && wanted->kind == PrimitiveType::Integer) {
            return true;
        }
    }
    if (const auto* given = std::get_if<SizedFloatType>(&argType->kind)) {
        if (const auto* wanted = std::get_if<SizedFloatType>(&paramType->kind);
            wanted && wanted->bits >= given->bits) {
            return true;
        }
    }

    // Recurse into compound types structurally rather than requiring exact
    // equality — e.g. `[Int]` vs `[Integer]` (the relaxation above, but
    // inside a list) and `String` (= `[Char]`) vs a generic `[A]` param
    // both need this, not just bare params.
    if (auto* paramList = std::get_if<ListType>(&paramType->kind)) {
        auto* argList = std::get_if<ListType>(&argType->kind);
        return argList && argMatchesParam(argList->element, paramList->element);
    }
    if (auto* paramTuple = std::get_if<TupleType>(&paramType->kind)) {
        auto* argTuple = std::get_if<TupleType>(&argType->kind);
        if (!argTuple || argTuple->elements.size() != paramTuple->elements.size()) {
            return false;
        }
        for (size_t i = 0; i < paramTuple->elements.size(); i++) {
            if (!argMatchesParam(argTuple->elements[i], paramTuple->elements[i])) {
                return false;
            }
        }
        return true;
    }
    if (auto* paramMap = std::get_if<MapType>(&paramType->kind)) {
        auto* argMap = std::get_if<MapType>(&argType->kind);
        return argMap && argMatchesParam(argMap->key, paramMap->key) &&
               argMatchesParam(argMap->value, paramMap->value);
    }
    if (auto* paramOpt = std::get_if<OptionalType>(&paramType->kind)) {
        // `None` has no payload from which to infer an inner type, but it is
        // valid for every optional return/parameter type.
        if (auto* argNamed = std::get_if<NamedType>(&argType->kind);
            argNamed && argNamed->typeArgs.empty() &&
            argNamed->name == kex::names::kNoneConstructor) {
            return true;
        }
        auto* argOpt = std::get_if<OptionalType>(&argType->kind);
        return argOpt && argMatchesParam(argOpt->inner, paramOpt->inner);
    }
    // An optional never stands for its payload: `Just(0)` is no Integer. It
    // is a member of a union that names it, though: `String?` is a
    // `String | String?`. Refused here before the union rule below could ask
    // the members, a block ending in a `.try` on an Optional fit no
    // `Context -> Reply | Reply?` parameter it was not already typed from.
    if (std::holds_alternative<OptionalType>(argType->kind)) {
        const auto* paramUnion = std::get_if<UnionType>(&paramType->kind);
        if (!paramUnion) {
            return false;
        }
        for (const auto& member : paramUnion->members) {
            // Only an optional member, or a union nesting one (`Reply |
            // Outcome`): a bare `String` member still refuses it.
            const auto expanded = member ? resolve(expandTypeAliases(member)) : nullptr;
            if (expanded &&
                (std::holds_alternative<OptionalType>(expanded->kind) ||
                 std::holds_alternative<UnionType>(expanded->kind)) &&
                argMatchesParam(argType, member)) {
                return true;
            }
        }
        return false;
    }
    auto isStringType = [](const TypePtr& t) -> bool {
        if (auto* n = std::get_if<NamedType>(&t->kind)) {
            return n->typeArgs.empty() &&
                   (n->name == kex::names::kStringType || n->name == kex::names::kFilePathType);
        }
        if (auto* p = std::get_if<PrimitiveType>(&t->kind)) {
            return p->kind == PrimitiveType::String;
        }
        return false;
    };
    // FunctionType param — e.g. `(T-1) -> Bool` vs `(T81) -> Bool`. Without
    // this branch both sides fall to typesEqual which fails on mismatched
    // TypeVar ids even though both are permissive. Recurse into params and
    // result so lambda arguments to map/filter/each pass the checker.
    if (std::holds_alternative<FuncType>(paramType->kind)) {
        auto* argFn = std::get_if<FuncType>(&argType->kind);
        if (!argFn) {
            return isPermissive(argType);
        }
        // `(A) -> (B) -> C` and `(A, B) -> C` are the same callable shape
        // in Kex. Normalize both sides before comparing so a multi-parameter
        // lambda matches a curried source annotation (and vice versa).
        auto flatten = [](const TypePtr& type, std::size_t wanted) {
            std::pair<std::vector<TypePtr>, TypePtr> result{{}, type};
            auto current = type;
            // Its own parameters always count, so `{ |n| ... }` is no function
            // of none. One a function answers counts only as far as asked for,
            // or when it takes no parameters and so asks for nothing more.
            while (auto* fn = std::get_if<FuncType>(&current->kind)) {
                if (current != type && result.first.size() >= wanted && !fn->params.empty()) {
                    break;
                }
                result.first.insert(result.first.end(), fn->params.begin(), fn->params.end());
                current = fn->result;
            }
            result.second = current;
            return result;
        };
        auto [paramParams, paramResult] =
            flatten(paramType, std::numeric_limits<std::size_t>::max());
        // Only as many as are asked for: what `{ |i| { |x| x * i } }` answers
        // to an `A -> B` is a function, not a second parameter.
        auto [argParams, argResult] = flatten(argType, paramParams.size());
        // A block may DESTRUCTURE a tuple element instead of naming it:
        // `pairs.each do |k, v|` over `[(String, Int)]` binds one element
        // across two parameters, and both backends spread it. The checker was
        // the only thing that disagreed.
        //
        // Decidable from the ARGUMENT alone, which is what makes it cheap:
        // expected-type propagation has already given the block's first
        // parameter the element type, so a 2-parameter block over
        // `[(String, Int)]` arrives here as `((String, Int), T2) -> Void`.
        // A first parameter that is a tuple of exactly as many elements as the
        // block has parameters is a destructuring block; anything else is a
        // real arity error and still reported as one.
        if (argParams.size() != paramParams.size()) {
            if (paramParams.size() != 1 || argParams.size() < 2) {
                return false;
            }
            if (auto* spread = std::get_if<TupleType>(&argParams[0]->kind)) {
                if (spread->elements.size() != argParams.size()) {
                    return false;
                }
            } else if (
                !isPermissive(paramParams[0]) ||
                !std::all_of(argParams.begin(), argParams.end(), [&](const TypePtr& p) {
                    return isPermissive(p);
                })) {
                // Something IS known and it does not line up: a real arity
                // error, still reported. Only the case where neither side
                // knows anything is let through — `@conditions.each do |c, v|`
                // over a record field the checker has not resolved to a tuple.
                // Rejecting there would fail a program both backends run.
                return false;
            }
            if (isVoidLike(paramResult)) {
                return true;
            }
            return argMatchesParam(argResult, paramResult);
        }
        for (size_t i = 0; i < paramParams.size(); i++) {
            // Function parameters are contravariant: a callback offered to a
            // context must accept everything the context may pass.
            if (!argMatchesParam(paramParams[i], argParams[i])) {
                return false;
            }
        }
        // Void as the expected return means "result discarded" — accept any body type.
        if (isVoidLike(paramResult)) {
            return true;
        }
        return argMatchesParam(argResult, paramResult);
    }
    // NamedType with type args — e.g. `Range<Number>` param vs `Range<Integer>` arg.
    // Recurse into type arguments structurally so the inner types get the same
    // trait-relaxation treatment (argMatchesParam, not typesEqual).
    if (auto* paramNamed = std::get_if<NamedType>(&paramType->kind)) {
        auto* argNamed = std::get_if<NamedType>(&argType->kind);
        // A variant of an ADT is a value of that ADT; a parameter written as
        // one variant (`FileMode.Write`) takes that variant only.
        if (argNamed && (!argNamed->variant.empty() || !paramNamed->variant.empty()) &&
            argNamed->name == paramNamed->name &&
            argNamed->shadowsPrelude == paramNamed->shadowsPrelude) {
            return paramNamed->variant.empty() || argNamed->variant == paramNamed->variant;
        }
        // A bare name suffix-matches a qualified one (`Version` is
        // `Kex.Version`), but a constructor's singleton type is no spelling
        // of a type at all: NetErrorKind's `Backend` is not a `Kex.Backend`.
        const bool sameType =
            argNamed && argNamed->shadowsPrelude == paramNamed->shadowsPrelude &&
            (argNamed->name == paramNamed->name ||
             (argNamed->variant.empty() && namedTypesMatch(argNamed->name, paramNamed->name)));
        if (!sameType) {
            if (isStringType(argType) && isStringType(paramType)) {
                return true;
            }
            return false;
        }
        // An unparameterized receiver declaration is the erased/wildcard
        // form of the named type. For example, `make Range` functions apply to
        // inferred `Range<Integer>` and `Range<Char>` values.
        if (paramNamed->typeArgs.empty()) {
            return true;
        }
        // The same for a value of the type written without its arguments
        // (`Ask(Process)`): a `Process<A>` parameter takes it.
        if (argNamed->typeArgs.empty()) {
            return true;
        }
        if (argNamed->typeArgs.size() != paramNamed->typeArgs.size()) {
            return false;
        }
        for (size_t i = 0; i < paramNamed->typeArgs.size(); i++) {
            if (!argMatchesParam(argNamed->typeArgs[i], paramNamed->typeArgs[i])) {
                return false;
            }
        }
        return true;
    }
    // UnionType param (e.g. type alias `Level = :a | :b | :c`) — arg
    // matches if it matches any branch of the union.
    if (auto* paramUnion = std::get_if<UnionType>(&paramType->kind)) {
        for (const auto& member : paramUnion->members) {
            if (member && argMatchesParam(argType, member)) {
                return true;
            }
        }
        return false;
    }

    if (isVoidLike(argType) && isVoidLike(paramType)) {
        return true;
    }

    if (isStringType(argType) && isStringType(paramType)) {
        return true;
    }

    return typesEqual(argType, paramType);
}

auto TypeChecker::recordCalledLikeFunction(const std::string& name) const -> bool {
    // The name's own last part is the type's: `Kex.Intrinsic.Kex.backend()`
    // is a function of a module, whatever its first letter.
    const auto last = name.substr(name.rfind('.') + 1);
    if (last.empty() || !std::isupper(static_cast<unsigned char>(last.front()))) {
        return false;
    }
    NamedType written;
    written.name = name;
    if (findRecordFields(written) == m_recordFields.end()) {
        return false;
    }
    // Unless something callable has that name: a constructor, a function.
    return resolveConstructor(name).candidates.empty() && !m_userSignatures.contains(name) &&
           importedCandidates(name).empty();
}

auto TypeChecker::withWrittenLetters(const TypePtr& type) const -> TypePtr {
    std::function<TypePtr(const TypePtr&)> written = [&](const TypePtr& part) -> TypePtr {
        const auto resolved = resolve(part);
        if (const auto id = typeVariableId(resolved)) {
            if (const auto letter = m_rigidVars.find(*id); letter != m_rigidVars.end()) {
                return Type::named(letter->second);
            }
            return resolved;
        }
        return mapTypeChildren(resolved, written);
    };
    return type ? written(type) : type;
}

auto TypeChecker::blockResultMismatch(const TypePtr& expected, const TypePtr& given) const
    -> std::optional<std::pair<TypePtr, TypePtr>> {
    // `(A, B) -> C` and `A -> B -> C` are one shape: the result is what is
    // left after every parameter.
    const auto flatten = [&](TypePtr type) {
        std::size_t params = 0;
        while (const auto* function = std::get_if<FuncType>(&resolve(type)->kind)) {
            params += function->params.size();
            type = function->result;
        }
        return std::pair{params, resolvedThroughout(type)};
    };
    const auto [wantedParams, wanted] = flatten(expected);
    const auto [givenParams, produced] = flatten(given);
    // A block spreading a tuple over its parameters (`{ |a, b| … }` for one
    // `(A, B)`) takes one element as a whole, which is the shape it reaches
    // here as: the whole tuple first, then the rest of its elements
    // (argMatchesParam's destructuring block). It answers the element as
    // any other block does: `Stream.from((0, 1)) { |a, b| (b, a + b, 0) }`
    // went unchecked and failed at run time.
    const bool spreads = [&] {
        const auto* function = std::get_if<FuncType>(&resolve(given)->kind);
        if (wantedParams != 1 || givenParams < 2 || !function || function->params.empty()) {
            return false;
        }
        const auto* tuple = std::get_if<TupleType>(&resolve(function->params.front())->kind);
        return tuple && tuple->elements.size() == givenParams;
    }();
    // A result still open (a letter this call did not fix, an unknown, a
    // bound), or one nothing reads, says nothing yet.
    const auto open = [&](const TypePtr& type) {
        if (const auto id = typeVariableId(type)) {
            return !m_rigidVars.contains(*id);
        }
        return isUndetermined(type) || std::holds_alternative<ConstrainedType>(type->kind);
    };
    if ((wantedParams != givenParams && !spreads) || !wanted || !produced || open(wanted) ||
        open(produced) || isVoidLike(wanted) || std::holds_alternative<NeverType>(produced->kind) ||
        argMatchesParam(produced, wanted)) {
        return std::nullopt;
    }
    // A seed narrower than what the block makes of it is no mistake: the
    // letter is their join. `reduce(Empty) { |tree, x| tree.insert(x) }`
    // seeds with the one variant and folds into the whole Tree. Not into a
    // union the block made up: `then item else None` on an `T?` seed is a
    // `T` where the seed's `T?` is matched.
    if (!std::holds_alternative<UnionType>(produced->kind) && argMatchesParam(wanted, produced)) {
        return std::nullopt;
    }
    return std::pair{wanted, produced};
}

auto TypeChecker::hasAnnotatedSignatureForReceiver(
    const std::string& name,
    const TypePtr& receiverType,
    std::size_t arity,
    const std::string& module) const -> bool {
    auto it = m_annotatedReceiverKeys.find(name);
    if (it == m_annotatedReceiverKeys.end()) {
        return false;
    }
    return it->second.contains({module, annotatedReceiverKey(receiverType, arity)});
}

auto TypeChecker::noteAnnotatedReceiver(
    const std::string& name,
    const TypePtr& receiverType,
    const Signature& signature,
    const std::string& module) -> void {
    // Past the receiver; a defaulted trailing parameter makes the contract one
    // for each arity from the required ones to all of them.
    const auto all = signature.params.size() - 1;
    const auto required = signature.requiredParams.value_or(signature.params.size()) - 1;
    for (auto arity = std::min(required, all); arity <= all; ++arity) {
        m_annotatedReceiverKeys[name].insert({module, annotatedReceiverKey(receiverType, arity)});
    }
}

auto TypeChecker::annotatedReceiverKey(const TypePtr& receiverType, std::size_t arity) const
    -> std::string {
    const auto receiver = resolve(receiverType);
    const auto* named = std::get_if<NamedType>(&receiver->kind);
    const bool generic =
        named &&
        std::all_of(named->typeArgs.begin(), named->typeArgs.end(), [&](const TypePtr& arg) {
            return std::holds_alternative<TypeVar>(resolve(arg)->kind);
        });
    return typeToString(generic ? headShapeOf(receiver) : receiver) + "/" + std::to_string(arity);
}

auto TypeChecker::bindThis(const TypePtr& type, const TypePtr& receiver) -> TypePtr {
    if (!type) {
        return type;
    }
    if (isThisPlaceholder(type)) {
        return receiver;
    }
    return mapTypeChildren(type, [&](const TypePtr& child) { return bindThis(child, receiver); });
}

auto TypeChecker::sameFunction(const Signature& left, const Signature& right) const -> bool {
    if (!sameParameters(left, right)) {
        return false;
    }
    const auto traitOf = [&](const Signature& signature) -> std::string {
        const auto found = signature.clause ? m_traitDefaultClauses.find(signature.clause)
                                            : m_traitDefaultClauses.end();
        return found == m_traitDefaultClauses.end() ? std::string{} : found->second;
    };
    return traitOf(left) == traitOf(right);
}

auto TypeChecker::outrankedFunction(
    const std::vector<Signature>& declared, const Signature& function) const -> bool {
    if (function.makeModule == m_currentModulePath) {
        return false;
    }
    // Of two imported modules' the first answers, as one signature did when
    // the second was not kept.
    bool earlier = true;
    for (const auto& other : declared) {
        if (&other == &function) {
            earlier = false;
            continue;
        }
        if (other.makeModule != function.makeModule &&
            (other.makeModule == m_currentModulePath ||
             (earlier && makeModuleVisible(other.makeModule))) &&
            sameFunction(other, function)) {
            return true;
        }
    }
    return false;
}

auto TypeChecker::displayTypes(const Signature& sig) const -> DisplayedTypes {
    // Collect TypeVar IDs in order of first appearance, then remap to
    // sequential negative IDs so they display as A, B, C, ... regardless
    // of the internal counter state when the signature was built.
    std::unordered_map<int, int> varRemap;
    int nextNeg = -1;
    std::function<void(const TypePtr&)> collectVars = [&](const TypePtr& t) {
        if (!t) {
            return;
        }
        if (const auto* var = std::get_if<TypeVar>(&t->kind)) {
            if (!varRemap.count(var->id)) {
                varRemap[var->id] = nextNeg--;
            }
            return;
        }
        forEachTypeChild(t, collectVars);
    };
    for (const auto& p : sig.params) {
        collectVars(p);
    }
    collectVars(sig.result);

    std::function<TypePtr(const TypePtr&)> remap = [&](const TypePtr& t) -> TypePtr {
        if (!t) {
            return t;
        }
        return std::visit(
            [&](const auto& node) -> TypePtr {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, TypeVar>) {
                    auto it = varRemap.find(node.id);
                    return it != varRemap.end() ? Type::genericLetter(it->second) : t;
                } else {
                    return mapTypeChildren(t, remap);
                }
            },
            t->kind);
    };

    auto displayType = [&](const TypePtr& t) -> std::string {
        // Unknown is the checker's gradual internal representation. In a
        // public callable signature it corresponds to source-level `Any`, not
        // an inference failure named "unknown".
        if (std::holds_alternative<UnknownType>(t->kind)) {
            return "Any";
        }
        if (auto* constrained = std::get_if<ConstrainedType>(&t->kind)) {
            return constrained->traitName;
        }
        return typeToString(remap(t));
    };
    DisplayedTypes shown;
    for (const auto& param : sig.params) {
        shown.params.push_back(displayType(param));
    }
    shown.result = displayType(sig.result);
    return shown;
}

auto TypeChecker::displaySignature(const std::string& name, const Signature& sig) const
    -> std::string {
    const auto shown = displayTypes(sig);
    std::string result = sourceName(name) + " : ";
    for (size_t i = 0; i < sig.params.size(); ++i) {
        const auto& param = sig.params[i];
        auto text = shown.params[i];
        // A function-typed parameter needs parentheses of its own, or its
        // arrow merges into the signature's: `filter : [A] -> (A -> Bool) -> [A]`
        // rather than `[A] -> A -> Bool -> [A]`, which reads as three
        // parameters. A union parameter needs them too: `(Duration | Integer) -> Void`,
        // since `Duration | Integer -> Void` reads as `Duration | (Integer -> Void)`.
        if (param && (std::holds_alternative<FuncType>(param->kind) ||
                      std::holds_alternative<UnionType>(param->kind))) {
            text = "(" + text + ")";
        }
        result += text + " -> ";
    }
    // The result needs the same parenthesization as a function-typed
    // parameter: `mk : String -> (String -> String)`, not
    // `mk : String -> String -> String`, which reads as a flat 2-parameter
    // function rather than a 1-parameter function returning one (#350).
    auto resultText = shown.result;
    if (sig.result && std::holds_alternative<FuncType>(sig.result->kind)) {
        resultText = "(" + resultText + ")";
    }
    result += resultText;
    return result;
}

auto TypeChecker::functionsNamed(const std::string& written) const -> std::vector<NamedFunction> {
    std::vector<NamedFunction> result;
    const bool qualified = kex::mangle::hasScope(written);
    const auto scope = qualified ? kex::mangle::scopeOf(written) : std::string();
    const auto member = kex::mangle::memberOf(written);
    // The type a receiver function is made for, as a caller names it: `List`
    // for `[A]`, `Range` for `Range<A>`.
    const auto receiverOf = [&](const Signature& signature) -> std::string {
        if (signature.params.empty() || !signature.params.front()) {
            return {};
        }
        const auto receiver = expandTypeAliases(signature.params.front());
        if (std::holds_alternative<ListType>(receiver->kind)) {
            return "List";
        }
        if (std::holds_alternative<MapType>(receiver->kind)) {
            return "Map";
        }
        if (std::holds_alternative<OptionalType>(receiver->kind)) {
            return "Optional";
        }
        if (const auto* named = std::get_if<NamedType>(&receiver->kind)) {
            return named->name;
        }
        if (const auto* constrained = std::get_if<ConstrainedType>(&receiver->kind)) {
            return constrained->traitName;
        }
        return typeToString(receiver);
    };
    const auto madeFor = [&](const Signature& signature) {
        const auto receiver = receiverOf(signature);
        return receiver == scope || kex::mangle::memberOf(receiver) == scope;
    };

    if (const auto user = m_userSignatures.find(written); user != m_userSignatures.end()) {
        for (const auto& signature : user->second) {
            result.push_back({written, scope, signature});
        }
        return result;
    }
    // A receiver function is documented with the type it is made for; the
    // module that compiled it (the prelude's `Prelude`) is no caller's name.
    const auto imported = [&](const ImportedFunction& function) -> NamedFunction {
        if (function.isReceiverFunction) {
            const auto receiver = receiverOf(function.signature);
            return {qualified ? written : member, receiver, function.signature};
        }
        const auto& owner = function.sourceModule.empty() ? scope : function.sourceModule;
        return {
            qualified || owner.empty() ? written : kex::mangle::qualify(owner, member), owner,
            function.signature};
    };
    for (const auto* function : importedCandidates(written)) {
        result.push_back(imported(*function));
    }
    if (!result.empty() || !qualified) {
        return result;
    }
    // `List.first`, `Point.norm`: a function a `make` gives the type, which
    // no module publishes under that name. Its receiver is its first
    // parameter.
    for (const auto* function : importedCandidates(member)) {
        if (function->isReceiverFunction && madeFor(function->signature)) {
            result.push_back(imported(*function));
        }
    }
    if (const auto functions = m_receiverSignatures.find(member);
        functions != m_receiverSignatures.end()) {
        for (const auto& signature : functions->second) {
            if (madeFor(signature)) {
                result.push_back({written, scope, signature});
            }
        }
    }
    return result;
}

// The module whose function a capture names, by the rules a call of the name
// follows: `~Mod.fn` resolves `Mod` as `Mod.fn(x)` would (an alias, an
// enclosing module, a module a `using` opened); a bare `~fn` is the
// program's free function it reaches, else one a `using` imported from a
// unit compiled apart. "" for a top-level function or the prelude's.
auto TypeChecker::captureModule(const ast::CurryExpr& capture) const -> std::string {
    if (!capture.module.empty()) {
        return resolveModulePath(capture.module, capture.name);
    }
    std::vector<Signature> visible;
    std::set<std::string> hidden;
    if (const auto* reached = reachableFreeFunctions(capture.name, false, visible, hidden);
        reached && !reached->empty()) {
        return reached->front().declaringModule;
    }
    if (const auto imported = usingImportedFunctions(capture.name, false); !imported.empty()) {
        return imported.front()->sourceModule;
    }
    return {};
}

// `each` takes `X -> Void`: what the block answers is thrown away, and with it
// the failure a `.try` in it leaves as its result.
auto TypeChecker::refuseDiscardedTries(const ast::Expr& value, const TypePtr& expected) -> void {
    const auto* block = std::get_if<ast::Lambda>(&value.kind);
    const auto failures = block ? m_blockFailures.find(block) : m_blockFailures.end();
    const auto type = expandTypeAliases(resolve(expected));
    const auto* function = std::get_if<FuncType>(&type->kind);
    if (!function || failures == m_blockFailures.end()) {
        return;
    }
    const auto result = resolve(function->result);
    const auto* primitive = std::get_if<PrimitiveType>(&result->kind);
    if (!primitive || primitive->kind != PrimitiveType::Void) {
        return;
    }
    // Wrapping its plain value would not help: the failure has nowhere to go.
    if (m_diagnostics && !block->body.empty() && block->body.back()) {
        const auto& last = block->body.back()->location;
        std::erase_if(*m_diagnostics, [&](const Diagnostic& said) {
            return said.code == diag::Code::TrySuccessNotWrappedBlock &&
                   said.location.file == last.file && said.location.line == last.line &&
                   said.location.column == last.column;
        });
    }
    for (const auto& at : failures->second) {
        const auto key = std::string(at.file) + ":" + std::to_string(at.line) + ":" +
                         std::to_string(at.column) + ":try-in-discarded-block";
        if (m_reportedOnce.insert(key).second) {
            error(diag::Code::TryInDiscardedBlock, at);
        }
    }
}

// A capture of a function, decided: the function named, not called
// (`FunctionReference`, owner its qualified name). A local binding captured
// is the value it holds, nothing to decide.
auto TypeChecker::noteCaptureFlow(
    const ast::Expr* value, const TypePtr& expected, const TypePtr& declared) -> void {
    if (!value || !expected) {
        return;
    }
    const auto type = expandTypeAliases(resolve(expected));
    // As the parameter is declared: `Block<X>` keeps what the block returns,
    // also in a call where `X` is Void.
    refuseDiscardedTries(*value, declared ? declared : type);
    if (const auto* curry = std::get_if<ast::CurryExpr>(&value->kind)) {
        if (const auto* function = std::get_if<FuncType>(&type->kind); function && function->foul) {
            m_capturesIntoFoul.insert(value);
        }
        // An operator capture, its operands decided by the function it is
        // passed as. The operator is one of the fixed set `~(op)` takes, its
        // name the token spelled.
        if (curry->isOperator) {
            for (const auto token :
                 {TokenType::Plus, TokenType::Minus, TokenType::Star, TokenType::Slash,
                  TokenType::Percent, TokenType::Caret, TokenType::LessThan, TokenType::LessEq,
                  TokenType::GreaterThan, TokenType::GreaterEq}) {
                if (tokenTypeName(token) == curry->name) {
                    m_pendingOperatorCaptures.push_back({token, value, expected});
                }
            }
        }
        if (const auto* function = std::get_if<FuncType>(&type->kind);
            function && function->params.size() == 1 && !curry->isOperator &&
            curry->argGroups.empty() && !(curry->mayNameLocal() && lookupVar(curry->name))) {
            std::vector<Signature> visible;
            std::set<std::string> hidden;
            const auto* reached = curry->module.empty()
                                      ? reachableFreeFunctions(curry->name, false, visible, hidden)
                                      : nullptr;
            m_pendingCaptureCalls.push_back(
                {value, curry, function->params.front(),
                 reached ? *reached : std::vector<Signature>{}});
        }
        return;
    }
    if (const auto* list = std::get_if<ast::ListExpr>(&value->kind)) {
        if (const auto* elements = std::get_if<ListType>(&type->kind)) {
            for (const auto& element : list->elements) {
                noteCaptureFlow(element.get(), elements->element);
            }
        }
    }
}

auto TypeChecker::captureOwnerType(const ast::CurryExpr& capture, SourceLocation location)
    -> TypePtr {
    if (capture.module.empty() || capture.isOperator) {
        return nullptr;
    }
    std::vector<Diagnostic> aside;
    auto* reported = m_diagnostics;
    m_diagnostics = &aside;
    auto owner = typeNamed(capture.module, location);
    m_diagnostics = reported;
    if (!aside.empty() || !owner) {
        return nullptr;
    }
    owner = expandTypeAliases(resolve(owner));
    // A type of open parameters (`List`) is no one receiver: `~List.wrap` is
    // Monad's requirement, which no list receives (decideCaptureAsOwnerCall).
    if (std::holds_alternative<UnknownType>(owner->kind) || !isFullyConcrete(owner)) {
        return nullptr;
    }
    return owner;
}

auto TypeChecker::decideCaptureAsCall(
    const ast::Expr& value,
    const ast::CurryExpr& capture,
    const TypePtr& receiver,
    const std::vector<TypePtr>& extra) -> void {
    // Only on a receiver type already known in full: checking the call must
    // not bind a type variable of the program it is checked inside.
    const auto receiverType = resolve(receiver);
    if (m_captureCalls.count(&value) || !isFullyConcrete(receiverType)) {
        return;
    }
    std::vector<TypePtr> extraTypes;
    for (const auto& type : extra) {
        extraTypes.push_back(resolve(type));
        if (!isFullyConcrete(extraTypes.back())) {
            return;
        }
    }
    // A capture qualified by its module (`~String.upperCase`) is that call
    // only when the module is the receiver's own type: another module names a
    // function that may not be the receiver's.
    if (!capture.module.empty()) {
        const auto owner = captureOwnerType(capture, value.location);
        if (!owner || !typesEqual(expandTypeAliases(receiverType), owner)) {
            return;
        }
    }
    constexpr const char* kReceiver = "__capture";
    auto receiverExpr = std::make_unique<ast::Expr>();
    receiverExpr->location = value.location;
    receiverExpr->kind = ast::Identifier{kReceiver};
    auto call = std::make_unique<ast::Expr>();
    call->location = value.location;
    ast::DotCall function;
    function.receiver = std::move(receiverExpr);
    function.name = capture.name;
    for (std::size_t i = 0; i < extraTypes.size(); ++i) {
        auto argument = std::make_unique<ast::Expr>();
        argument->location = value.location;
        argument->kind = ast::Identifier{std::string(kReceiver) + std::to_string(i + 1)};
        function.args.push_back(std::move(argument));
    }
    call->kind = std::move(function);
    // Checked aside: what it would report is not the program's to hear, and
    // a call that does not check is simply not decided.
    std::vector<Diagnostic> aside;
    auto* reported = m_diagnostics;
    m_diagnostics = &aside;
    // Unknown functions are reported at the end of the check; one this call
    // met is not the program's either.
    const auto unresolved = m_unresolvedFunctions;
    const auto unresolvedImports = m_unresolvedFunctionImports;
    pushScope();
    defineVar(kReceiver, receiverType);
    for (std::size_t i = 0; i < extraTypes.size(); ++i) {
        defineVar(std::string(kReceiver) + std::to_string(i + 1), extraTypes[i]);
    }
    inferExpr(*call);
    popScope();
    m_diagnostics = reported;
    m_unresolvedFunctions = unresolved;
    m_unresolvedFunctionImports = unresolvedImports;
    const auto* decided = &std::get<ast::DotCall>(call->kind);
    const bool clean = std::none_of(aside.begin(), aside.end(), [](const Diagnostic& diagnostic) {
        return diagnostic.level == Diagnostic::Level::Error;
    });
    if (clean && m_resolvedCalls.count(decided)) {
        m_captureCalls[&value] = call.get();
    }
    // Kept either way: the checker's tables may point into it.
    m_captureCallNodes.push_back(std::move(call));
}

auto TypeChecker::constructorRequirementArity(const std::string& type, const std::string& function)
    -> std::optional<std::size_t> {
    if (lookupVar(type) || m_bodyTypeVars.contains(type)) {
        return std::nullopt;
    }
    for (const auto& [_, trait] : m_traits.all()) {
        if (trait.paramKinds.empty() || trait.paramKinds[0] == 0) {
            continue;
        }
        const auto requirement = std::find_if(
            trait.requiredFunctions.begin(), trait.requiredFunctions.end(),
            [&](const auto& r) { return r.name == function && implicitReceivers(r) == 1; });
        if (requirement == trait.requiredFunctions.end()) {
            continue;
        }
        const auto implementors = m_traits.implementorsOf(trait.name);
        if (std::find(implementors.begin(), implementors.end(), type) != implementors.end()) {
            return requirementParams(*requirement).size();
        }
    }
    return std::nullopt;
}

auto TypeChecker::decideCaptureAsOwnerCall(const ast::Expr& value, const ast::CurryExpr& capture)
    -> TypePtr {
    if (capture.isOperator || capture.module.empty() || !capture.argGroups.empty()) {
        return nullptr;
    }
    // `~M.wrap` with `M is Monad`, `~T.combine` with `T is Monoid`: the
    // requirement through the bounded type letter, the call it stands for
    // `M.wrap(x)` / `T.combine(a, b)` as written (kexhq/kex#902).
    const auto letter =
        lookupVar(capture.module) ? m_bodyTypeVars.end() : m_bodyTypeVars.find(capture.module);
    const bool throughLetter = letter != m_bodyTypeVars.end();
    // Its receiver, when it takes one first, is a value of the letter's type.
    bool receiverFirst = false;
    const auto arity = throughLetter
                           ? letterRequirementArity(letter->second, capture.name, receiverFirst)
                           : constructorRequirementArity(capture.module, capture.name);
    if (!arity) {
        return nullptr;
    }
    constexpr const char* kArgument = "__capture";
    auto owner = std::make_unique<ast::Expr>();
    owner->location = value.location;
    if (throughLetter) {
        owner->kind = ast::UpperIdentifier{capture.module};
    } else {
        owner->kind = ast::Identifier{capture.module};
    }
    ast::DotCall function;
    function.receiver = std::move(owner);
    function.name = capture.name;
    function.parenthesized = true;
    std::vector<TypePtr> params;
    for (std::size_t i = 0; i < *arity; ++i) {
        auto argument = std::make_unique<ast::Expr>();
        argument->location = value.location;
        argument->kind = ast::Identifier{std::string(kArgument) + std::to_string(i + 1)};
        function.args.push_back(std::move(argument));
        params.push_back(i == 0 && receiverFirst ? letter->second : freshTypeVar());
    }
    auto call = std::make_unique<ast::Expr>();
    call->location = value.location;
    call->kind = std::move(function);
    // Checked aside, as decideCaptureAsCall checks its call.
    std::vector<Diagnostic> aside;
    auto* reported = m_diagnostics;
    m_diagnostics = &aside;
    const auto unresolved = m_unresolvedFunctions;
    const auto unresolvedImports = m_unresolvedFunctionImports;
    pushScope();
    for (std::size_t i = 0; i < params.size(); ++i) {
        defineVar(std::string(kArgument) + std::to_string(i + 1), params[i]);
    }
    const auto result = inferExpr(*call);
    popScope();
    m_diagnostics = reported;
    m_unresolvedFunctions = unresolved;
    m_unresolvedFunctionImports = unresolvedImports;
    const bool clean = std::none_of(aside.begin(), aside.end(), [](const Diagnostic& diagnostic) {
        return diagnostic.level == Diagnostic::Level::Error;
    });
    // A call through a letter is decided as one: dispatched on the type it
    // is passed, or the receiver requirement called on its first value.
    const bool decided =
        clean && (m_decidedCalls.count(call.get()) || m_typeVariableReceivers.count(call.get()) ||
                  m_letterReceiverCalls.count(call.get()));
    if (decided) {
        m_captureCalls[&value] = call.get();
        m_ownerCaptureCalls.insert(&value);
    }
    m_captureCallNodes.push_back(std::move(call));
    if (!decided) {
        return nullptr;
    }
    for (auto& param : params) {
        param = resolve(param);
    }
    return Type::func(std::move(params), resolve(result));
}

auto TypeChecker::letterRequirementArity(
    const TypePtr& variable, const std::string& function, bool& receiverFirst)
    -> std::optional<std::size_t> {
    const auto placeholder = resolve(variable);
    std::vector<std::string> traits;
    if (const auto* bound = std::get_if<ConstrainedType>(&placeholder->kind)) {
        traits.push_back(bound->traitName);
    } else if (const auto* both = std::get_if<IntersectionType>(&placeholder->kind)) {
        for (const auto& member : both->members) {
            if (const auto* bound = std::get_if<ConstrainedType>(&resolve(member)->kind)) {
                traits.push_back(bound->traitName);
            }
        }
    }
    for (const auto& name : traits) {
        const auto* trait = m_traits.get(name);
        if (!trait) {
            continue;
        }
        for (const auto& required : trait->requiredFunctions) {
            if (required.name != function) {
                continue;
            }
            // A trait over constructors' requirement that writes no receiver
            // takes none (`wrap : A -> F<A>`, `M.wrap(x)`), as
            // constructorRequirementArity counts it; any other takes its
            // receiver first (`combine :> This -> This`, `T.combine(a, b)`).
            const bool overConstructors = !trait->paramKinds.empty() && trait->paramKinds[0] > 0;
            if (overConstructors && implicitReceivers(required) == 1) {
                return requirementParams(required).size();
            }
            receiverFirst = implicitReceivers(required) == 1;
            return requirementArity(required);
        }
    }
    return std::nullopt;
}

auto TypeChecker::decideCapture(const ast::Expr& expr, const ast::CurryExpr& capture) -> void {
    if (capture.isOperator || (capture.mayNameLocal() && lookupVar(capture.name))) {
        return;
    }
    m_decidedCalls[&expr] = {
        CallKind::FunctionReference, kex::mangle::qualify(captureModule(capture), capture.name)};
}

// The program's free functions a bare `name` reaches from here, for a call
// and a capture alike: a declaration the current module owns first (its
// bare declaration, else its own definition, published only under the
// qualified name), else the bare-name table, which holds every module's. A
// plain name reaches only the ones its module may see: a name `using Router,
// only: [get]` left out (`put`) is not borrowed from Router to fail at run
// time (#496), and another module's private `table` does not stand in for
// the `table` this module imported (#494). The modules left out go to
// `hidden`; `visible` is the storage a filtered answer points into. Null
// when nothing is reached.
auto TypeChecker::isTestBuiltin(const std::string& name, const Signature& signature) -> bool {
    return !signature.clause && signature.declaringModule.empty() && signature.makeModule.empty() &&
           names::testBuiltinNamed(name);
}

auto TypeChecker::reachesTestBuiltin(const std::string& name) const -> bool {
    if (!names::testBuiltinNamed(name)) {
        return false;
    }
    std::vector<Signature> visible;
    std::set<std::string> hidden;
    const auto isBuiltin = [&](const Signature& signature) {
        return isTestBuiltin(name, signature);
    };
    // One of the program's own takes the name from the prelude's.
    if (const auto* reached = reachableFreeFunctions(name, false, visible, hidden);
        reached && !reached->empty()) {
        return std::all_of(reached->begin(), reached->end(), isBuiltin);
    }
    const auto imported = importedHintSignatures(name, nullptr);
    return usingImportedFunctions(name, /*asFunction=*/false).empty() && !imported.empty() &&
           std::all_of(imported.begin(), imported.end(), isBuiltin);
}

auto TypeChecker::reachableFreeFunctions(
    const std::string& name,
    bool isDotCall,
    std::vector<Signature>& visible,
    std::set<std::string>& hidden) const -> const std::vector<Signature>* {
    const std::vector<Signature>* userSignatures = nullptr;
    if (auto scoped = m_scopedDeclaredSignatures.find(m_currentModulePath + "\n" + name);
        !m_currentModulePath.empty() && scoped != m_scopedDeclaredSignatures.end()) {
        userSignatures = &scoped->second;
    }
    // The same preference for a declaration the module owns WITHOUT an
    // annotation (`let render = Template.html(...)`): it is published only
    // under its qualified name, so the bare-name lookup below would pick
    // another module's same-named function instead — `Template.render`,
    // once the Template source is merged into the build (kexhq/kex#385).
    else if (auto own = m_userSignatures.find(kex::mangle::qualify(m_currentModulePath, name));
             !isDotCall && !m_currentModulePath.empty() && !kex::mangle::hasScope(name) &&
             own != m_userSignatures.end() && !own->second.empty()) {
        userSignatures = &own->second;
    } else if (auto user = m_userSignatures.find(name); user != m_userSignatures.end()) {
        userSignatures = &user->second;
    }
    // A free function called on a receiver (`1.zed`) is reached by the same
    // `using` a bare call needs: one of a module never imported passed the
    // checker and was undefined when it ran (kexhq/kex#1542).
    if (!userSignatures || kex::mangle::hasScope(name)) {
        return userSignatures;
    }
    // On a receiver, a module's function over one of its own types is that
    // type's, reached without a `using`: `conn.close` is `TCP.close(Conn)`
    // (spec/nested_module_receiver_function.kex).
    const auto ownTypeReceiver = [&](const Signature& signature) {
        if (!isDotCall || signature.params.empty() || signature.declaringModule.empty()) {
            return false;
        }
        const auto* named = std::get_if<NamedType>(&resolve(signature.params.front())->kind);
        return named && resolveRecordName(named->name).starts_with(signature.declaringModule + ".");
    };
    for (const auto& signature : *userSignatures) {
        if (freeFunctionVisible(signature.declaringModule, name) || ownTypeReceiver(signature)) {
            visible.push_back(signature);
        } else {
            hidden.insert(signature.declaringModule);
        }
    }
    // Inside a module, the program's top-level function steps aside for one
    // the module declares or imports by that name: `main.kex`'s own `table`
    // took the place of the `table` a module imported with `using
    // App.Shapes, only: [table]` (#494).
    const auto topLevel = [](const Signature& signature) {
        return signature.declaringModule.empty();
    };
    if (!m_currentModulePath.empty() && std::any_of(visible.begin(), visible.end(), topLevel) &&
        !std::all_of(visible.begin(), visible.end(), topLevel)) {
        std::erase_if(visible, topLevel);
        hidden.insert("");
    }
    if (hidden.empty()) {
        return userSignatures;
    }
    return visible.empty() ? nullptr : &visible;
}

auto TypeChecker::checkCall(
    const std::string& name,
    const std::vector<TypePtr>& argTypes,
    SourceLocation loc,
    bool isDotCall,
    const ast::DotCall* dotCall,
    const ast::Expr* callExpr,
    const std::vector<const ast::Expr*>* argumentExprs) -> TypePtr {
    auto result = checkCallCore(name, argTypes, loc, isDotCall, dotCall, callExpr, argumentExprs);
    // Decision 4 with several parameters of a bare trait result: the call's
    // type is the body's at these arguments (`combine(1, 2.5)` is a Float).
    if (result && (std::holds_alternative<ConstrainedType>(result->kind) ||
                   (std::holds_alternative<NamedType>(result->kind) &&
                    m_traits.lookup(std::get<NamedType>(result->kind).name)))) {
        if (traitResultFunction(name)) {
            if (auto atCall = callResultAt(name, argTypes)) {
                return atCall;
            }
        }
    }
    // Decision 1: an unannotated function's call is its body at these
    // arguments (`shout("a")` is a String when `shout(s) = s.upperCase`).
    // So is one whose type keeps a letter no argument decided: `first((1, 2))`
    // under `first((a, _)) = a`.
    const auto* gapped = result ? std::get_if<UnknownType>(&result->kind) : nullptr;
    if (result &&
        (gapped ? !gapped->written
                : !m_openParameters && containsTypeVariable(resolvedThroughout(result)))) {
        if (auto atCall = callResultAt(name, argTypes)) {
            return atCall;
        }
    }
    // A call on a value whose type is not known yet answers what every
    // function it may reach answers, when they all agree on one concrete
    // type: `"${x}"` is a String whatever `x` turns out to be. Not a written
    // `Any`, on which a call needs narrowing first (decision 7).
    if (isDotCall && !argTypes.empty() && result) {
        const auto* gap = std::get_if<UnknownType>(&result->kind);
        const auto receiver = resolve(argTypes.front());
        const auto* writtenAny = std::get_if<UnknownType>(&receiver->kind);
        if (gap && !gap->written && isUndetermined(receiver) &&
            !(writtenAny && writtenAny->written)) {
            if (auto common = commonCandidateResult(name, argTypes)) {
                return common;
            }
        }
    }
    return result;
}

auto TypeChecker::someRecordHasField(const std::string& name) const -> bool {
    for (const auto& [record, fields] : m_recordFields) {
        if (fields.count(name)) {
            return true;
        }
    }
    if (m_importedInterfaces) {
        for (const auto& [record, fields] : m_importedInterfaces->recordFieldNames) {
            if (fields.count(name)) {
                return true;
            }
        }
    }
    return false;
}

auto TypeChecker::commonCandidateResult(
    const std::string& name, const std::vector<TypePtr>& argTypes) -> TypePtr {
    const auto arity = argTypes.size();
    // A field of that name may be what is read: its type is the record's.
    if (someRecordHasField(name)) {
        return nullptr;
    }
    TypePtr common;
    bool any = false;
    bool agree = true;
    const auto consider = [&](const Signature& signature) {
        const auto required = signature.requiredParams.value_or(signature.params.size());
        if (arity < required || arity > signature.params.size()) {
            return;
        }
        // Only a candidate the other arguments fit is one this call may reach,
        // and its letters are what they bind (`to(String)` is a `String?`).
        std::unordered_map<int, TypePtr> bound;
        std::function<void(const TypePtr&, const TypePtr&)> bind = [&](const TypePtr& param,
                                                                       const TypePtr& arg) {
            const auto p = resolve(param);
            const auto a = resolve(arg);
            if (const auto* var = std::get_if<TypeVar>(&p->kind); var && isGenericLetter(*var)) {
                bound.try_emplace(var->id, a);
                return;
            }
            const auto* pn = std::get_if<NamedType>(&p->kind);
            const auto* an = std::get_if<NamedType>(&a->kind);
            if (pn && an && pn->typeArgs.size() == an->typeArgs.size()) {
                for (std::size_t i = 0; i < pn->typeArgs.size(); ++i) {
                    bind(pn->typeArgs[i], an->typeArgs[i]);
                }
            }
        };
        for (std::size_t i = 1; i < arity && i < signature.params.size(); ++i) {
            if (!argTypes[i] || !argMatchesParam(argTypes[i], signature.params[i])) {
                return;
            }
            bind(signature.params[i], argTypes[i]);
        }
        any = true;
        std::function<TypePtr(const TypePtr&)> substitute = [&](const TypePtr& type) -> TypePtr {
            if (const auto* var = std::get_if<TypeVar>(&type->kind); var && isGenericLetter(*var)) {
                const auto found = bound.find(var->id);
                return found == bound.end() ? type : found->second;
            }
            return mapTypeChildren(type, substitute);
        };
        const auto result = signature.result ? resolve(substitute(signature.result)) : nullptr;
        if (!result || !isConcreteValue(result) || containsTypeVariable(result) ||
            anyType(result, [&](const TypePtr& node) { return isThisPlaceholder(node); })) {
            agree = false;
        } else if (!common) {
            common = result;
        } else if (!typesEqual(common, result)) {
            // Not the union of their results (§4.5 rule 4's reading): in an
            // unannotated body that reports, at the definition, errors that
            // hold only for some arguments, which decision 1 forbids. The
            // call stays open, and each call checks it with its own types.
            agree = false;
        }
    };
    for (const auto* table : {&m_receiverSignatures, &m_userSignatures}) {
        if (const auto found = table->find(name); found != table->end()) {
            for (const auto& signature : found->second) {
                consider(signature);
            }
        }
    }
    // What a trait requires of a value it may hold, the value as receiver:
    // `combine : This -> This` follows the value, `to : Type<T> -> T?` does
    // not.
    for (const auto& [_, trait] : m_traits.all()) {
        for (const auto& required : trait.requiredFunctions) {
            if (required.name != name) {
                continue;
            }
            auto withReceiver = required;
            withReceiver.params.insert(
                withReceiver.params.begin(), Type::named(kex::names::kThisType));
            if (withReceiver.requiredParams) {
                withReceiver.requiredParams = *withReceiver.requiredParams + 1;
            }
            consider(withReceiver);
        }
    }
    for (const auto* imported : importedCandidates(name)) {
        consider(imported->signature);
    }
    return any && agree ? common : nullptr;
}

auto TypeChecker::parameterKind(const TypePtr& type) const -> ParameterKind {
    const auto resolved = resolve(type);
    if (std::holds_alternative<TypeVar>(resolved->kind) ||
        std::holds_alternative<UnknownType>(resolved->kind)) {
        return ParameterKind::Open;
    }
    if (std::holds_alternative<ConstrainedType>(resolved->kind)) {
        return ParameterKind::Bound;
    }
    if (const auto* named = std::get_if<NamedType>(&resolved->kind);
        named && isTrait(named->name)) {
        return ParameterKind::Bound;
    }
    // `F<A>` over a constructor variable: a higher-kinded trait's
    // requirement (§8.2), not any one type's function.
    if (const auto* applied = std::get_if<TypeApp>(&resolved->kind);
        applied && !std::holds_alternative<NamedType>(resolve(applied->head)->kind)) {
        return ParameterKind::Bound;
    }

    return ParameterKind::Concrete;
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::ownerOfCall(
    const std::vector<TypePtr>& argTypes,
    const std::string& function,
    const std::string& winnerModule,
    bool competing) -> OwnerDecision {
    if (argTypes.empty()) {
        return {};
    }
    const auto receiver = resolve(argTypes.front());
    const auto* named = std::get_if<NamedType>(&receiver->kind);
    const bool erased = isUndetermined(receiver) || (named && named->name == kex::names::kAnyType);
    if (erased) {
        return {
            winnerModule != names::kPreludeModule && competing ? CallOwner::Value
                                                               : CallOwner::Winner};
    }
    if (auto own = ownTypeAnswers(argTypes, function); own && own->home != winnerModule) {
        return {CallOwner::ReceiverType, std::move(*own)};
    }
    return {};
}

// The backend module of the receiver's own type when that type answers
// What the receiver's own type answers `function` with, at one signature: its
// `make` block's (declared there, or a trait default it inherits) — not
// overloaded by argument type, which lowering dispatches — or else a function
// of its home module over it. A type of this program, or of a unit compiled
// apart (from its own module, inherited defaults only); nothing for any other.
auto TypeChecker::ownTypeAnswers(const std::vector<TypePtr>& argTypes, const std::string& function)
    -> std::optional<OwnAnswer> {
    const auto* named = std::get_if<NamedType>(&resolve(argTypes.front())->kind);
    if (!named || (!named->shadowsPrelude && m_preludeShadows.contains(named->name))) {
        // The prelude's type under a name the program reuses is not the
        // program's: its imported functions answer for it.
        return std::nullopt;
    }
    const auto owner = ownTypeIdentity(named->name);
    const auto home = typeHomeModule(owner);
    if (!home) {
        return std::nullopt;
    }
    // What its own module emits for it: a trait's required function or a default
    // from the trait's body. A function over a trait it claims
    // (`inspected(value: Inspectable)`) is the trait home's, not the type's.
    const auto inherits =
        m_traits.implementsInHome(m_traits.implementorKey(argTypes.front()), function);
    if (!home->empty()) {
        // A default of a trait an opt-in stdlib module declares and claims
        // for the type (Algebra's Monoid for Rational) is that module's: the
        // type's own unit never saw the claim, and emits no such function.
        const auto traits =
            m_traits.declaringTraits(m_traits.implementorKey(argTypes.front()), function);
        const auto ownerModule = kex::mangle::scopeOf(owner);
        const bool optInTraits =
            m_importedInterfaces && !traits.empty() &&
            std::all_of(traits.begin(), traits.end(), [&](const std::string& trait) {
                const auto dot = trait.rfind('.');
                if (dot == std::string::npos) {
                    return false;
                }
                const auto module = trait.substr(0, dot);
                const auto imported = m_importedInterfaces->modules.find(module);
                return module != ownerModule && imported != m_importedInterfaces->modules.end() &&
                       !imported->second.automaticImport &&
                       imported->second.backendModule.rfind("Kex.", 0) == 0;
            });
        if (optInTraits) {
            return std::nullopt;
        }
        return inherits ? std::optional<OwnAnswer>({owner, *home, {}}) : std::nullopt;
    }
    // Only a `make` the call's candidates include: in scope here, or of the
    // type's own module. One of a module not imported (`Patcher`'s `make
    // Measure`) is no answer of the type's.
    std::size_t declared = 0;
    if (auto local = m_receiverSignatures.find(function); local != m_receiverSignatures.end()) {
        for (const auto& signature : local->second) {
            if (signature.params.empty() ||
                !(makeModuleVisible(signature.makeModule) ||
                  signature.makeModule == kex::mangle::scopeOf(owner)) ||
                outrankedFunction(local->second, signature)) {
                continue;
            }
            const auto* receiver = std::get_if<NamedType>(&resolve(signature.params.front())->kind);
            if (receiver && ownTypeIdentity(receiver->name) == owner &&
                signature.params.size() == argTypes.size()) {
                ++declared;
            }
        }
    }
    if (declared > 1) {
        return std::nullopt; // overloaded by argument: dispatched
    }
    if (declared == 1 || inherits) {
        return OwnAnswer{owner, {}, {}};
    }
    // A function of the type's own module whose receiver is the type:
    // `TCP.close(connection: Conn)` for a `TCP.Conn`.
    const auto dot = owner.rfind('.');
    if (dot == std::string::npos) {
        return std::nullopt;
    }
    const auto functions =
        m_userSignatures.find(kex::mangle::qualify(owner.substr(0, dot), function));
    if (functions == m_userSignatures.end()) {
        return std::nullopt;
    }
    const bool overOwnType = std::any_of(
        functions->second.begin(), functions->second.end(), [&](const Signature& signature) {
            if (signature.params.size() != argTypes.size()) {
                return false;
            }
            const auto* receiver = std::get_if<NamedType>(&resolve(signature.params.front())->kind);
            return receiver && ownTypeIdentity(receiver->name) == owner;
        });
    if (!overOwnType) {
        return std::nullopt;
    }
    return OwnAnswer{owner, {}, owner.substr(0, dot) + "." + function};
}

// One name for a type however it is written: a record's or ADT's identity
// (resolveRecordName), and for a distinct type registered under both its
// spellings (`ThingId` and `ThingIds.ThingId`) the qualified one, when
// exactly one of this program's declarations has it.
auto TypeChecker::ownTypeIdentity(const std::string& name) const -> std::string {
    const auto identity = resolveRecordName(name);
    if (identity != name || identity.find('.') != std::string::npos ||
        m_programRecords.contains(identity)) {
        return identity;
    }
    std::string qualified;
    for (const auto& distinct : m_programDistinctTypes) {
        if (distinct.ends_with("." + name)) {
            if (!qualified.empty()) {
                return name; // two modules: as written
            }
            qualified = distinct;
        }
    }
    return qualified.empty() ? name : qualified;
}

// Where `type` is declared: "" for this program, the backend module of the
// unit compiled apart that declares it (`Bags.Bag` is `Bags`'s), or nothing
// for the prelude's and everything else.
auto TypeChecker::typeHomeModule(const std::string& type) const -> std::optional<std::string> {
    if (m_programRecords.contains(type) || m_programDistinctTypes.contains(type)) {
        return std::string{};
    }
    if (!m_importedInterfaces) {
        return std::nullopt;
    }
    const ImportedModuleInterface* home = nullptr;
    for (const auto& [name, module] : m_importedInterfaces->modules) {
        if (module.compiledApart && type.starts_with(name + ".") &&
            (!home || name.size() > home->sourceModule.size())) {
            home = &module;
        }
    }
    if (!home) {
        return std::nullopt;
    }
    return home->backendModule;
}

} // namespace kex::semantic

namespace kex::semantic {

// A type that claims a trait has what the trait requires, even where its own
// functions are not on record (`Kilo(Watt).factor` on Units.SI's unannotated
// `let factor(@Kilo(unit))`): the requirement types the call, and the value
// decides the implementation at run time, as for a trait-typed receiver.
auto TypeChecker::claimedTraitAnswers(
    const std::vector<TypePtr>& argTypes, const std::string& name, const ast::Expr* callExpr)
    -> TypePtr {
    if (argTypes.empty()) {
        return nullptr;
    }
    const auto [trait, required] = m_traits.requiredFunction(resolve(argTypes.front()), name);
    if (!trait || argTypes.size() != required->params.size() + 1) {
        return nullptr;
    }
    if (!traitInReach(trait->name)) {
        return nullptr;
    }
    if (callExpr) {
        m_decidedCalls[callExpr] = {CallKind::TraitFunction, trait->name};
    }
    return required->result;
}

// A trait an opt-in module declares answers only where that module is in
// scope: `"".blank?` needs `using Blankable`, though the claim that a String
// is Blankable is on record everywhere.
auto TypeChecker::traitInReach(const std::string& trait) const -> bool {
    const auto dot = trait.rfind('.');
    if (dot == std::string::npos || !m_importedInterfaces) {
        return true;
    }
    const auto module = trait.substr(0, dot);
    const auto imported = m_importedInterfaces->modules.find(module);
    return imported == m_importedInterfaces->modules.end() || imported->second.automaticImport ||
           makeModuleVisible(module);
}

auto TypeChecker::traitFunctionInReach(const TypePtr& type, const std::string& function) const
    -> bool {
    const auto traits = m_traits.declaringTraits(m_traits.implementorKey(type), function);
    return std::any_of(traits.begin(), traits.end(), [&](const std::string& trait) {
        return traitInReach(trait);
    });
}

auto TypeChecker::hiddenOptInModule(const std::string& name, const TypePtr& receiver) const
    -> std::string {
    if (!m_importedInterfaces || !receiver || isUndetermined(resolve(receiver))) {
        return {};
    }
    std::string hidden;
    const auto offer = [&](const std::string& module) {
        const auto imported = m_importedInterfaces->modules.find(module);
        // A module a `using` already names, with `only:` or `except:`
        // leaving the function out, is not missing a `using`.
        if (imported != m_importedInterfaces->modules.end() && !imported->second.automaticImport &&
            !makeModuleVisible(module) && (hidden.empty() || module < hidden)) {
            hidden = module;
        }
    };
    if (const auto functions = m_importedInterfaces->receiverFunctions.find(name);
        functions != m_importedInterfaces->receiverFunctions.end()) {
        for (const auto& function : functions->second) {
            if (!function.signature.params.empty() &&
                !importedFunctionVisible(function, /*throughReceiver=*/true, receiver) &&
                argMatchesParam(receiver, function.signature.params.front())) {
                offer(function.sourceModule);
            }
        }
    }
    for (const auto& trait : m_traits.declaringTraits(m_traits.implementorKey(receiver), name)) {
        if (!traitInReach(trait)) {
            offer(trait.substr(0, trait.rfind('.')));
        }
    }
    return hidden;
}

// A requirement fixes how many values its call takes, whichever type answers
// it: `w.combine()` for `combine : This -> This` lacks its argument, and was
// waved through to fail at run time (found by `make fuzz-metamorphic`).
auto TypeChecker::missesRequiredArity(
    const Signature& required, std::size_t given, const std::string& name, SourceLocation loc)
    -> bool {
    // `describe : () -> String` takes nothing but its receiver.
    const bool none = requirementParams(required).size() != required.params.size();
    const auto receivers = implicitReceivers(required);
    const auto most = requirementArity(required);
    const auto least =
        (none ? 0 : required.requiredParams.value_or(required.params.size())) + receivers;
    if (given >= least && given <= most) {
        return false;
    }
    error(
        diag::Code::WrongArgumentCount, loc,
        {{"name", sourceName(name)},
         {"expected", std::to_string(most)},
         {"actual", std::to_string(given)}});
    return true;
}

// A function a trait gives the receiver's type, required or a default body,
// takes as many values as it is declared with, whichever type answers it:
// `a.min()` for Comparable's `let min(other: This)` lacks its argument, and
// was waved through as the type's own answer, to fail at run time on both
// backends (found by `make fuzz-metamorphic`).
auto TypeChecker::missesTraitArity(
    const std::vector<TypePtr>& argTypes, const std::string& name, SourceLocation loc) -> bool {
    if (argTypes.empty()) {
        return false;
    }
    const auto receiver = resolve(argTypes.front());
    // The type's own function of the name, at this count, answers it instead.
    if (const auto own = m_receiverSignatures.find(name); own != m_receiverSignatures.end()) {
        for (const auto& signature : own->second) {
            if (signature.params.size() == argTypes.size() && !signature.params.empty() &&
                !std::holds_alternative<ConstrainedType>(signature.params.front()->kind) &&
                argMatchesParam(receiver, signature.params.front())) {
                return false;
            }
        }
    }
    if (const auto [trait, required] = m_traits.requiredFunction(receiver, name); required) {
        return missesRequiredArity(*required, argTypes.size(), name, loc);
    }
    const auto given = argTypes.size();
    bool defined = false;
    bool fits = false;
    std::size_t most = 0;
    const auto consider = [&](std::size_t least, std::size_t upper) {
        defined = true;
        most = std::max(most, upper);
        fits = fits || (given >= least && given <= upper);
    };
    // A default of a trait compiled apart is filed with the receiver functions,
    // its receiver the trait itself (`Comparable`'s `min`).
    if (m_importedInterfaces) {
        if (const auto functions = m_importedInterfaces->receiverFunctions.find(name);
            functions != m_importedInterfaces->receiverFunctions.end()) {
            for (const auto& function : functions->second) {
                const auto& signature = function.signature;
                const auto* constrained =
                    signature.params.empty()
                        ? nullptr
                        : std::get_if<ConstrainedType>(&signature.params.front()->kind);
                if (constrained && m_traits.satisfies(receiver, constrained->traitName)) {
                    consider(
                        signature.requiredParams.value_or(signature.params.size()),
                        signature.params.size());
                }
            }
        }
    }
    // One of this program's traits: its default's clauses, as written.
    for (const auto& [traitName, functions] : m_traitDefaults) {
        if (!m_traits.satisfies(receiver, traitName)) {
            continue;
        }
        for (const auto* function : functions) {
            if (!function || function->name != name) {
                continue;
            }
            for (const auto& clause : function->clauses) {
                const bool explicitReceiver = ast::takesReceiverPattern(clause);
                const std::size_t receivers = explicitReceiver ? 0 : 1;
                std::size_t least = clause.params.size();
                while (least > 0 && clause.params[least - 1].defaultValue) {
                    least--;
                }
                consider(least + receivers, clause.params.size() + receivers);
            }
        }
    }
    if (!defined || fits) {
        return false;
    }
    error(
        diag::Code::WrongArgumentCount, loc,
        {{"name", sourceName(name)},
         {"expected", std::to_string(most)},
         {"actual", std::to_string(given)}});
    return true;
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::bodyBindings() const -> BodyBindings {
    BodyBindings bindings;
    if (m_scopeStack.empty()) {
        return bindings;
    }
    bindings.tracked = true;
    bindings.scope = m_scopeStack.size() - 1;
    for (auto& name : m_scopeStack.back().names()) {
        bindings.before.insert(std::move(name));
    }
    return bindings;
}

auto TypeChecker::rescueCannotSee(const std::string& name, SourceLocation at) -> bool {
    if (m_rescueBlind.empty()) {
        return false;
    }
    const auto scope = bindingScope(name);
    if (!scope) {
        return false;
    }
    for (const auto& blind : m_rescueBlind) {
        if (blind.scope == *scope && blind.names.contains(name)) {
            error(diag::Code::RescueReadsBodyLocal, at, {{"name", name}});
            return true;
        }
    }
    return false;
}

// A rescue clause binds names exactly like a match clause: its patterns
// introduce locals its guard and body can see, and `rescue |e|` binds the
// caught error. `rescue return` exits the enclosing function, so its
// expression is no arm.
auto TypeChecker::checkRescue(
    const ast::RescueBlock& rescue,
    const BodyBindings* body,
    const std::function<void(const TypePtr&, const ast::Expr&)>& onArm,
    const std::vector<std::pair<SourceLocation, TypePtr>>* tries,
    bool ownBlock) -> void {
    // The arms cannot read what the body bound: the failure may have left
    // the body before it did. Its parameters they can.
    RescueBlind blind;
    if (body && body->tracked && body->scope < m_scopeStack.size()) {
        blind.scope = body->scope;
        for (auto& name : m_scopeStack[body->scope].names()) {
            if (!body->before.contains(name)) {
                blind.names.insert(std::move(name));
            }
        }
    }
    struct Blind {
        std::vector<RescueBlind>& frames;
        ~Blind() {
            frames.pop_back();
        }
    } blindGuard{m_rescueBlind};
    m_rescueBlind.push_back(std::move(blind));
    // Each error of a sum type a `.try` can fail with needs an arm, or it
    // crashes at run time as one no handler took (kexhq/kex#879). Checked
    // like a match on the error, one sum type at a time; an arm whose
    // pattern this cannot weigh (a name, a type, a record) takes them all.
    if (tries && !rescue.isCatchAll && !rescue.isInlineReturn) {
        std::set<std::string> checked;
        for (const auto& [location, operand] : *tries) {
            const auto* result = std::get_if<NamedType>(&resolve(operand)->kind);
            if (!result || result->name != kex::names::kResultType ||
                result->typeArgs.size() != 2) {
                continue;
            }
            const auto errorType = resolve(result->typeArgs[1]);
            const auto* sumType = std::get_if<NamedType>(&errorType->kind);
            if (!sumType || !m_adtVariants.contains(sumType->name) ||
                !checked.insert(sumType->name).second) {
                continue;
            }
            const auto& variants = m_adtVariants.at(sumType->name);
            std::set<std::string> covered;
            bool all = false;
            for (const auto& clause : rescue.clauses) {
                if (clause.guard && *clause.guard) {
                    continue;
                }
                for (const auto& pat : clause.patterns) {
                    if (!pat || comparesConstant(*pat)) {
                        continue;
                    }
                    if (const auto* ctor = std::get_if<ast::ConstructorPattern>(&pat->kind)) {
                        if (std::find(variants.begin(), variants.end(), ctor->name) !=
                            variants.end()) {
                            covered.insert(ctor->name);
                        }
                    } else if (
                        !std::holds_alternative<ast::LiteralPattern>(pat->kind) &&
                        !std::holds_alternative<ast::ListPattern>(pat->kind) &&
                        !std::holds_alternative<ast::TuplePattern>(pat->kind) &&
                        !std::holds_alternative<ast::RangePattern>(pat->kind)) {
                        all = true;
                    }
                }
            }
            std::string missing;
            for (const auto& variant : variants) {
                if (!covered.contains(variant)) {
                    missing += (missing.empty() ? "" : ", ") + variant;
                }
            }
            if (!all && !missing.empty()) {
                error(
                    diag::Code::RescueMissesError, location,
                    {{"cases", missing}, {"type", typeToString(errorType)}});
            }
        }
    }
    for (const auto& clause : rescue.clauses) {
        pushScope();
        for (const auto& pat : clause.patterns) {
            if (pat) {
                checkPatternArity(*pat);
                bindPatternVars(*pat);
            }
        }
        if (clause.guard && *clause.guard) {
            checkCondition(**clause.guard, diag::Code::GuardNotBool);
        }
        if (clause.body) {
            auto armType = inferExpr(*clause.body);
            if (onArm && !alwaysReturns(*clause.body)) {
                onArm(armType, *clause.body);
            }
        }
        popScope();
    }
    if (!rescue.catchAllBody.empty()) {
        pushScope();
        if (!rescue.catchAllParam.empty()) {
            defineVar(rescue.catchAllParam, Type::unknown());
        }
        auto catchAllType = inferBody(rescue.catchAllBody);
        if (onArm && !alwaysReturns(rescue.catchAllBody) && rescue.catchAllBody.back()) {
            onArm(catchAllType, *rescue.catchAllBody.back());
        }
        popScope();
    }
    if (rescue.inlineReturnExpr) {
        // `rescue return x` leaves the function with `x`, wherever the
        // rescue is: checked as the clause's other `return`s are
        // (kexhq/kex#876). A block's own rescue is the exception: there `x`
        // is the block call's value, and the function carries on
        // (kexhq/kex#1137).
        auto returned = inferExpr(*rescue.inlineReturnExpr);
        if (m_clauseReturns && !ownBlock && m_blockDepth == m_clauseTriesDepth) {
            m_clauseReturns->push_back({rescue.inlineReturnExpr.get(), returned});
        }
    }
}

} // namespace kex::semantic

namespace kex::semantic {

// Read as no match for `A?`, the union left `A` open and `.or(0)` on an
// `Integer? | String?` answered whatever was asked of it (kexhq/kex#1406).
auto TypeChecker::mergedApplications(const TypePtr& type) const -> TypePtr {
    const auto whole = resolve(type);
    const auto* either = whole ? std::get_if<UnionType>(&whole->kind) : nullptr;
    if (!either || either->members.empty()) {
        return whole;
    }
    TypePtr merged = resolve(either->members.front());
    for (std::size_t m = 1; m < either->members.size(); ++m) {
        const auto next = resolve(either->members[m]);
        if (merged->kind.index() != next->kind.index()) {
            return whole;
        }
        if (const auto* named = std::get_if<NamedType>(&merged->kind)) {
            const auto& other = std::get<NamedType>(next->kind);
            if (!sameNamedType(*named, other) || named->variant != other.variant) {
                return whole;
            }
        } else if (
            !std::holds_alternative<ListType>(merged->kind) &&
            !std::holds_alternative<OptionalType>(merged->kind) &&
            !std::holds_alternative<MapType>(merged->kind) &&
            !std::holds_alternative<TupleType>(merged->kind)) {
            return whole;
        }
        std::vector<TypePtr> arguments;
        forEachTypeChild(next, [&](const TypePtr& child) { arguments.push_back(child); });
        std::size_t count = 0;
        forEachTypeChild(merged, [&](const TypePtr&) { ++count; });
        if (count == 0 || count != arguments.size()) {
            return whole;
        }
        std::size_t at = 0;
        merged = mapTypeChildren(
            merged, [&](const TypePtr& child) { return joinBranchType(child, arguments[at++]); });
    }
    return merged;
}

// A generic several parameters share is one type: `same : A -> A -> Bool`
// does not take `1` and `"s"`, nor `Process<A>.send` a String for a
// `Process<Msg>`. The arguments before bind it; the first one after that
// fits neither way is the conflict, with the type it had to be. Two
// numbers always agree (the numeric tower); an open type agrees.
auto TypeChecker::genericConflict(
    const Signature& sig,
    const std::vector<TypePtr>& argTypes,
    const std::function<TypePtr(std::size_t, const TypePtr&)>& selectedType)
    -> std::optional<std::pair<std::size_t, TypePtr>> {
    std::unordered_map<int, TypePtr> bound;
    std::function<TypePtr(const TypePtr&, const TypePtr&)> conflict =
        [&](const TypePtr& pattern, const TypePtr& given) -> TypePtr {
        if (!pattern || !given) {
            return nullptr;
        }
        auto actual = resolve(given);
        if (containsOpenType(actual)) {
            return nullptr;
        }
        int id = 0;
        if (const auto* tv = std::get_if<TypeVar>(&pattern->kind)) {
            id = tv->id;
        }
        if (const auto* c = std::get_if<ConstrainedType>(&pattern->kind)) {
            id = c->genericId;
        }
        if (isGenericLetter(typeVarFromId(id))) {
            const auto [it, fresh] = bound.try_emplace(id, actual);
            if (fresh || argMatchesParam(actual, it->second) ||
                argMatchesParam(it->second, actual) ||
                (isNumericType(actual) && isNumericType(it->second))) {
                return nullptr;
            }
            return it->second;
        }
        actual = mergedApplications(actual);
        const auto both = [&](const TypePtr& p, const TypePtr& a) { return conflict(p, a); };
        // A map is `{K: V}`, and the stdlib's functions on it are declared in
        // `make Map<K, V>`: read as no match, the receiver bound neither, and
        // `m.put("b", "x")` on a `{String: Integer}` passed (kexhq/kex#771).
        const auto* am = std::get_if<MapType>(&actual->kind);
        // What a map pattern had to be, its generics as the arguments bound them.
        const auto boundTo = [&](const TypePtr& p) -> TypePtr {
            int generic = 0;
            if (const auto* tv = std::get_if<TypeVar>(&p->kind)) {
                generic = tv->id;
            } else if (const auto* c = std::get_if<ConstrainedType>(&p->kind)) {
                generic = c->genericId;
            }
            const auto it = bound.find(generic);
            return generic < 0 && it != bound.end() ? it->second : p;
        };
        const auto mapConflict = [&](const TypePtr& key, const TypePtr& value) -> TypePtr {
            if (both(key, am->key) || both(value, am->value)) {
                return Type::map(boundTo(key), boundTo(value));
            }
            return nullptr;
        };
        if (const auto* pn = std::get_if<NamedType>(&pattern->kind);
            am && pn && pn->name == kex::names::kMapType && pn->typeArgs.size() == 2) {
            return mapConflict(pn->typeArgs[0], pn->typeArgs[1]);
        }
        if (const auto* pm = std::get_if<MapType>(&pattern->kind); am && pm) {
            return mapConflict(pm->key, pm->value);
        }
        if (const auto* pn = std::get_if<NamedType>(&pattern->kind)) {
            const auto* an = std::get_if<NamedType>(&actual->kind);
            if (!an || pn->name != an->name || pn->typeArgs.size() != an->typeArgs.size()) {
                return nullptr;
            }
            for (std::size_t k = 0; k < pn->typeArgs.size(); ++k) {
                if (both(pn->typeArgs[k], an->typeArgs[k])) {
                    return pattern;
                }
            }
        } else if (const auto* pl = std::get_if<ListType>(&pattern->kind)) {
            if (const auto* al = std::get_if<ListType>(&actual->kind);
                al && both(pl->element, al->element)) {
                return pattern;
            }
        } else if (const auto* po = std::get_if<OptionalType>(&pattern->kind)) {
            if (const auto* ao = std::get_if<OptionalType>(&actual->kind);
                ao && both(po->inner, ao->inner)) {
                return pattern;
            }
        } else if (const auto* pt = std::get_if<TupleType>(&pattern->kind)) {
            const auto* at = std::get_if<TupleType>(&actual->kind);
            if (!at || pt->elements.size() != at->elements.size()) {
                return nullptr;
            }
            for (std::size_t k = 0; k < pt->elements.size(); ++k) {
                if (both(pt->elements[k], at->elements[k])) {
                    return pattern;
                }
            }
        }
        return nullptr;
    };
    for (std::size_t i = 0; i < argTypes.size() && i < sig.params.size(); ++i) {
        const auto selected = selectedType(i, sig.params[i]);
        if (auto expected = conflict(sig.params[i], selected ? selected : argTypes[i])) {
            return std::pair{i, expected};
        }
    }
    return std::nullopt;
}

} // namespace kex::semantic

namespace kex::semantic {

// A literal where a sized integer goes is checked against the range that
// type holds: `let b: Byte = 300`, `let n: Int8 = 200`,
// `Binary.fromBytes([1, 300])`, `g(-1)` for `g(b: UInt16)`. The literal's own
// type is Integer, which a sized parameter takes. One where a Float goes is
// recorded as a float.
auto TypeChecker::settleLiterals(const ast::Expr& value, const TypePtr& expected) -> void {
    const auto sizedOf = [](const TypePtr& type) {
        return type ? std::get_if<SizedIntType>(&type->kind) : nullptr;
    };
    const auto fits = [&](const ast::Expr& literal, const SizedIntType& sized) {
        const ast::Expr* number = &literal;
        bool negated = false;
        if (const auto* unary = std::get_if<ast::UnaryOp>(&literal.kind);
            unary && unary->op == TokenType::Minus && unary->operand &&
            std::holds_alternative<ast::IntLiteral>(unary->operand->kind)) {
            number = unary->operand.get();
            negated = true;
        }
        const auto* integer = std::get_if<ast::IntLiteral>(&number->kind);
        if (!integer) {
            return true;
        }
        mpz_class held;
        if (held.set_str(integer->value, 10) != 0) {
            return false;
        }
        if (negated) {
            held = -held;
        }
        const auto [least, most] = integerRange(sized.bits, sized.isSigned);
        return held >= least && held <= most;
    };
    const auto report = [&](const ast::Expr& literal, const SizedIntType& sized) {
        const auto [least, most] = integerRange(sized.bits, sized.isSigned);
        errorOnce(
            diag::Code::SizedIntLiteralRange, literal.location,
            {{"type", typeToString(std::make_shared<Type>(Type{sized}))},
             {"low", least.get_str()},
             {"high", most.get_str()}});
    };
    if (!expected) {
        return;
    }
    const auto target = resolve(expected);
    if (const auto parts = literalParts(value, target)) {
        for (const auto& [part, wanted] : *parts) {
            settleLiterals(*part, wanted);
        }
        return;
    }
    if (const auto* sized = sizedOf(target); sized && !fits(value, *sized)) {
        report(value, *sized);
    }
    if (const auto* literal = integerLiteralOf(value); literal && isFloatTarget(target)) {
        m_floatLiterals.insert(literal);
    }
}

} // namespace kex::semantic

namespace kex::semantic {

// Whether `name` is a type this program knows by that name: a built-in, a
// record, an ADT or an alias. What a type name in value position, or a
// parameter written as one, has to be to stand for the type.
auto TypeChecker::namesKnownType(const std::string& name) const -> bool {
    // A type the imported sources declare counts too: `Binary`, `List`.
    return isPrimitiveTypeName(name) || m_recordFields.count(resolveRecordName(name)) ||
           m_adtVariants.count(name) || aliasNamed(name) ||
           (m_importedInterfaces && m_importedInterfaces->typeNames.count(name));
}

} // namespace kex::semantic

namespace kex::semantic {

// A plain number on the left of an operator whose right operand's type is
// `Numeric` (`2 - z`, `Math.E ^ w`): the number lifted into that type with
// `fromNumber`, then the type's own operator, as one expression checked
// aside, `__liftRight.fromNumber(__liftLeft) op __liftRight`. Its type, or
// null when the operands are no such pair or the expression does not check.
// A general rule: no type is named here (kexhq/kex#894).
//
// In a comparison the number may be on the right too (`half < 1` is
// `half < half.fromNumber(1)`): no type declares `<` for a number beside its
// `compare`, as it declares `+` (kexhq/kex#1412). An `==` it does declare for
// one is its own.
auto TypeChecker::comparesValues(TokenType op) -> bool {
    return op == TokenType::EqEq || op == TokenType::NotEq || op == TokenType::LessThan ||
           op == TokenType::GreaterThan || op == TokenType::LessEq || op == TokenType::GreaterEq;
}

auto TypeChecker::liftedOperator(
    const ast::Expr& expr, TokenType op, const TypePtr& leftType, const TypePtr& rightType)
    -> TypePtr {
    const bool compares = comparesValues(op);
    if (!compares && op != TokenType::Plus && op != TokenType::Minus && op != TokenType::Star &&
        op != TokenType::Slash && op != TokenType::Caret) {
        return nullptr;
    }
    const auto left = resolve(leftType);
    const auto right = resolve(rightType);
    if (!knownWhenChecked(left) || !knownWhenChecked(right)) {
        return nullptr;
    }
    const auto lifts = [&](const TypePtr& number, const TypePtr& into) {
        return !std::holds_alternative<ConstrainedType>(into->kind) &&
               m_traits.satisfies(number, kex::names::kNumberTrait) &&
               !m_traits.satisfies(into, kex::names::kNumberTrait) &&
               m_traits.satisfies(into, kex::names::kNumericTrait);
    };
    const bool liftsRight = compares && lifts(right, left);
    if (!liftsRight && !lifts(left, right)) {
        return nullptr;
    }
    if (compares) {
        const std::string written(tokenTypeName(op));
        for (const auto& name : {written, std::string{op == TokenType::NotEq ? "==" : ""}}) {
            if (name.empty()) {
                continue;
            }
            const auto declared = operatorOverloadsFor(left, name, importedCandidates(name, left));
            if (std::any_of(declared.begin(), declared.end(), [&](const auto& overload) {
                    return argMatchesParam(right, overload.signature.params[1]);
                })) {
                return nullptr;
            }
        }
    }
    constexpr const char* kLeft = "__liftLeft";
    constexpr const char* kRight = "__liftRight";
    const auto name = [&](const char* written) {
        auto identifier = std::make_unique<ast::Expr>();
        identifier->location = expr.location;
        identifier->kind = ast::Identifier{written};
        return identifier;
    };
    ast::DotCall lift;
    lift.receiver = name(liftsRight ? kLeft : kRight);
    lift.name = kex::names::kFromNumberFunction;
    lift.args.push_back(name(liftsRight ? kRight : kLeft));
    lift.parenthesized = true;
    auto lifted = std::make_unique<ast::Expr>();
    lifted->location = expr.location;
    lifted->kind = std::move(lift);
    auto applied = std::make_unique<ast::Expr>();
    applied->location = expr.location;
    applied->kind = liftsRight ? ast::BinaryOp{name(kLeft), op, std::move(lifted)}
                               : ast::BinaryOp{std::move(lifted), op, name(kRight)};
    // Checked aside: what it would report is not the program's to hear, and
    // an expression that does not check is simply no lift.
    std::vector<Diagnostic> aside;
    auto* reported = m_diagnostics;
    m_diagnostics = &aside;
    const auto unresolved = m_unresolvedFunctions;
    const auto unresolvedImports = m_unresolvedFunctionImports;
    pushScope();
    defineVar(kLeft, left);
    defineVar(kRight, right);
    const auto result = inferExpr(*applied);
    popScope();
    m_diagnostics = reported;
    m_unresolvedFunctions = unresolved;
    m_unresolvedFunctionImports = unresolvedImports;
    const bool clean = std::none_of(aside.begin(), aside.end(), [](const Diagnostic& diagnostic) {
        return diagnostic.level == Diagnostic::Level::Error;
    });
    // Kept either way: the checker's tables may point into it.
    const auto* decided = &m_liftedOperatorNodes.emplace_back(std::move(applied));
    if (!clean) {
        return nullptr;
    }
    m_liftedOperators[&expr] = decided;
    return resolve(result);
}

// The overload of `op` the right operand's type declares for the left
// operand, when the left one's type has none taking the right: what a
// commuting `+` or `*` applies to the two swapped (kexhq/kex#894). Only for
// a right type known when checked, and never between two numbers or two
// primitives, whose operator is built in.
auto TypeChecker::swappedOperatorOverload(
    const std::string& op,
    const TypePtr& leftType,
    const TypePtr& rightType,
    const std::vector<const ImportedFunction*>& imports) -> std::optional<OperatorOverload> {
    // Only these two commute: `2 - x` is not `x - 2`.
    if (op != "+" && op != "*") {
        return std::nullopt;
    }
    const auto left = resolve(leftType);
    const auto right = resolve(rightType);
    if (!knownWhenChecked(left) || !knownWhenChecked(right) ||
        std::holds_alternative<ConstrainedType>(right->kind) ||
        (std::holds_alternative<PrimitiveType>(left->kind) &&
         std::holds_alternative<PrimitiveType>(right->kind)) ||
        (m_traits.satisfies(left, "Number") && m_traits.satisfies(right, "Number"))) {
        return std::nullopt;
    }
    for (auto& overload : operatorOverloadsFor(left, op, importedCandidates(op, left))) {
        if (argMatchesParam(right, overload.signature.params[1])) {
            return std::nullopt;
        }
    }
    for (auto& overload : operatorOverloadsFor(right, op, imports)) {
        if (argMatchesParam(left, overload.signature.params[1])) {
            return overload;
        }
    }
    return std::nullopt;
}

auto TypeChecker::operatorOverloadsFor(
    const TypePtr& left,
    const std::string& op,
    const std::vector<const ImportedFunction*>& imported) -> std::vector<OperatorOverload> {
    std::vector<OperatorOverload> owned;
    // The left operand is of the overload's receiver type: a named type for a
    // named receiver (a variant for its ADT: `Watt` for `make SIUnit`), the
    // same primitive, or one satisfying the trait the receiver names (`make
    // Number do let *(m: Measure)`). argMatchesParam alone is gradual, and took
    // an `Optional<Optional<T>>` with an open `T` for Measure's `==` receiver.
    const auto resolvedLeft = resolve(left);
    const auto receiverIs = [&](const TypePtr& receiver) {
        if (const auto* param = std::get_if<NamedType>(&receiver->kind)) {
            if (m_traits.lookup(param->name)) {
                return m_traits.satisfies(resolvedLeft, param->name);
            }
            return std::holds_alternative<NamedType>(resolvedLeft->kind) &&
                   argMatchesParam(resolvedLeft, receiver);
        }
        return typesEqual(resolvedLeft, receiver);
    };
    const auto consider = [&](const Signature& signature, const ImportedFunction* imported) {
        if (signature.params.size() != std::size_t(2)) {
            return;
        }
        const auto receiverParam = resolve(signature.params[0]);
        if (std::holds_alternative<TypeVar>(receiverParam->kind) ||
            std::holds_alternative<UnknownType>(receiverParam->kind)) {
            return;
        }
        if (receiverIs(receiverParam)) {
            owned.push_back({signature, imported});
        }
    };
    if (const auto local = m_receiverSignatures.find(op); local != m_receiverSignatures.end()) {
        for (const auto& signature : local->second) {
            consider(signature, nullptr);
        }
    }
    for (const auto* function : imported) {
        consider(function->signature, function);
    }
    return owned;
}

auto TypeChecker::comparedExactly(
    const TypePtr& written,
    const std::vector<TypePtr>& typeArgs,
    std::unordered_set<std::string>& seen) const -> bool {
    if (!written) {
        return false;
    }
    const auto type = resolve(written);
    const auto all = [&](const std::vector<TypePtr>& types, const std::vector<TypePtr>& args) {
        return std::all_of(types.begin(), types.end(), [&](const TypePtr& member) {
            return comparedExactly(member, args, seen);
        });
    };
    return std::visit(
        [&](const auto& node) -> bool {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, PrimitiveType> || std::is_same_v<T, SizedIntType>) {
                // An Integer is never a Float: two of them are equal only as
                // the same integer.
                return true;
            } else if constexpr (std::is_same_v<T, OptionalType>) {
                return comparedExactly(node.inner, typeArgs, seen);
            } else if constexpr (std::is_same_v<T, ListType>) {
                return comparedExactly(node.element, typeArgs, seen);
            } else if constexpr (std::is_same_v<T, MapType>) {
                return comparedExactly(node.key, typeArgs, seen) &&
                       comparedExactly(node.value, typeArgs, seen);
            } else if constexpr (std::is_same_v<T, TupleType>) {
                return all(node.elements, typeArgs);
            } else if constexpr (std::is_same_v<T, UnionType>) {
                // A plain number beside a value of another `Numeric` type is
                // equal to it as one of that type (`Rational.of(2, 2) == 1`,
                // kexhq/kex#1490), which only the runtime's `==` sees.
                const auto any = [&](auto&& test) {
                    return std::any_of(node.members.begin(), node.members.end(), test);
                };
                const auto number = [&](const TypePtr& member) {
                    return m_traits.satisfies(member, kex::names::kNumberTrait);
                };
                const auto lifted = [&](const TypePtr& member) {
                    return !number(member) && m_traits.satisfies(member, kex::names::kNumericTrait);
                };
                return !(any(number) && any(lifted)) && all(node.members, typeArgs);
            } else if constexpr (std::is_same_v<T, TypeVar>) {
                // A declared type's own parameter, filled where it is used.
                const auto slot = -node.id - 1;
                return isGenericLetter(node) && slot >= 0 &&
                       static_cast<std::size_t>(slot) < typeArgs.size() &&
                       comparedExactly(typeArgs[static_cast<std::size_t>(slot)], {}, seen);
            } else if constexpr (std::is_same_v<T, NamedType>) {
                // Keyed by the whole type, its arguments included: `Box<Char>`
                // says nothing about `Box<Float>`.
                if (!seen.insert(typeToString(type)).second) {
                    // Met again inside itself: the rest of it decides.
                    return true;
                }
                // Its own `compare` decides `==` (Comparable), not the terms.
                if (equalByCompare(type)) {
                    return false;
                }
                const auto& args = node.typeArgs;
                if (const auto record = findRecordFields(node); record != m_recordFields.end()) {
                    return std::all_of(
                        record->second.begin(), record->second.end(), [&](const auto& field) {
                            return comparedExactly(field.second, args, seen);
                        });
                }
                const auto variants = m_adtVariants.find(node.name);
                if (variants == m_adtVariants.end()) {
                    return false;
                }
                for (const auto& constructor : variants->second) {
                    const auto* constructed = m_constructors.ofType(node.name, constructor);
                    if (!constructed) {
                        return false;
                    }
                    for (std::size_t i = 0; i < constructed->arity; i++) {
                        const int slot = i < constructed->slots.size() ? constructed->slots[i] : -1;
                        if (slot >= 0) {
                            if (static_cast<std::size_t>(slot) >= args.size() ||
                                !comparedExactly(args[static_cast<std::size_t>(slot)], {}, seen)) {
                                return false;
                            }
                        } else if (
                            !constructed->declaredHere || i >= constructed->payloadTypes.size() ||
                            !comparedExactly(constructed->payloadTypes[i], args, seen)) {
                            return false;
                        }
                    }
                }
                return true;
            } else {
                // A Float, a function, anything unknown or bounded only by a
                // trait: compared by the runtime.
                return false;
            }
        },
        type->kind);
}

auto TypeChecker::decideOperators(const ast::Program& program) -> void {
    const auto typeOf = [&](const ast::ExprPtr& operand) -> TypePtr {
        if (!operand) {
            return Type::unknown();
        }
        const auto found = m_typeMap.find(operand.get());
        return found == m_typeMap.end() ? Type::unknown() : resolve(found->second);
    };

    // The built-in operator, with what its operands are known to be.
    const auto primitive = [](const TypePtr& type, PrimitiveType::Kind kind) {
        const auto* p = std::get_if<PrimitiveType>(&type->kind);
        return p && p->kind == kind;
    };
    // A sized integer is an Integer that its type keeps in range.
    const auto integer = [&](const TypePtr& type) {
        return primitive(type, PrimitiveType::Integer) ||
               std::holds_alternative<SizedIntType>(type->kind);
    };
    const auto builtinOperands = [&](const TypePtr& left, const TypePtr& right) {
        const auto both = [&](PrimitiveType::Kind kind) {
            return primitive(left, kind) && primitive(right, kind);
        };
        if (integer(left) && integer(right)) {
            return BuiltinOperands::Integer;
        }
        if (std::holds_alternative<SizedFloatType>(left->kind) &&
            std::holds_alternative<SizedFloatType>(right->kind)) {
            return BuiltinOperands::Float;
        }
        if ((std::holds_alternative<SizedFloatType>(left->kind) && integer(right)) ||
            (integer(left) && std::holds_alternative<SizedFloatType>(right->kind))) {
            return BuiltinOperands::FloatAndInteger;
        }
        if (m_traits.satisfies(left, "Number") && m_traits.satisfies(right, "Number")) {
            return BuiltinOperands::Number;
        }
        if (both(PrimitiveType::String)) {
            return BuiltinOperands::String;
        }
        if (both(PrimitiveType::Char)) {
            return BuiltinOperands::Char;
        }
        return BuiltinOperands::Checked;
    };
    const auto decide = [&](const ast::Expr& expr, const ast::BinaryOp& node) {
        const std::string op(tokenTypeName(node.op));
        // What the operator's scope imported, as it was checked.
        const auto captured = m_operatorImports.find(&expr);
        const auto importsOf = [&](const std::string& name) {
            if (captured != m_operatorImports.end()) {
                if (const auto found = captured->second.find(name);
                    found != captured->second.end()) {
                    return found->second;
                }
            }
            return importedCandidates(name);
        };
        const auto overloadedAnywhere = [&](const std::string& name) {
            return m_receiverSignatures.contains(name) || !importsOf(name).empty();
        };
        const auto left = typeOf(node.left);
        const auto right = typeOf(node.right);
        const auto builtin = [&] {
            auto operands = builtinOperands(left, right);
            if (operands == BuiltinOperands::Checked &&
                (node.op == TokenType::EqEq || node.op == TokenType::NotEq)) {
                std::unordered_set<std::string> seenLeft;
                std::unordered_set<std::string> seenRight;
                if (comparedExactly(left, {}, seenLeft) && comparedExactly(right, {}, seenRight)) {
                    operands = BuiltinOperands::Exact;
                }
            }
            m_decidedCalls[&expr] = {CallKind::Builtin, {}, op, operands};
        };
        // Two numbers: the built-in operator, whatever overloads exist.
        if (m_traits.satisfies(left, "Number") && m_traits.satisfies(right, "Number")) {
            return builtin();
        }
        // A left value whose type is not known here: its own type decides
        // when it runs.
        if (!knownWhenChecked(left)) {
            if (overloadedAnywhere(op)) {
                m_decidedCalls[&expr] = {CallKind::Dispatch, {}, op};
            } else {
                builtin();
            }
            return;
        }
        const auto owner = typeToString(left);
        // The left type's own overload of `name` for an argument it takes,
        // if any; for `==`, one it does not take leaves the two values to
        // structural equality.
        const auto overloadTaking =
            [&](const std::string& name) -> std::optional<OperatorOverload> {
            for (auto& overload : operatorOverloadsFor(left, name, importsOf(name))) {
                if (argMatchesParam(right, overload.signature.params[1])) {
                    return overload;
                }
            }
            return std::nullopt;
        };
        // The operator as `implementation` (`==` for a `!=` that negates it)
        // of the left type: the imported function, or this unit's own.
        const auto decideAs = [&](const std::string& implementation,
                                  const ImportedFunction* imported) {
            DecidedCall decided{CallKind::Operator, owner, implementation};
            decided.negated = implementation != op;
            if (imported) {
                decided.backendModule = imported->backendModule;
                decided.function = imported->backendFunction;
            }
            m_decidedCalls[&expr] = std::move(decided);
        };
        // Two of the language's own primitives (String, Char, Bool, Atom, and
        // the numbers above) take the built-in operator: an implementor of
        // Comparable is given its `<` too, and String's `compare`, built on
        // `<`, would call itself.
        if (std::holds_alternative<PrimitiveType>(left->kind) &&
            std::holds_alternative<PrimitiveType>(right->kind)) {
            return builtin();
        }
        // Then the left type's own overload, for an argument it takes (a
        // distinct type's over the operator of what it erases to; Binary's
        // `+`); `!=` with no overload of its own negates the owner's `==`.
        if (const auto own = overloadTaking(op)) {
            return decideAs(op, own->imported);
        }
        const bool notEqual = node.op == TokenType::NotEq;
        const std::string equal(tokenTypeName(TokenType::EqEq));
        if (const auto own = notEqual ? overloadTaking(equal) : std::nullopt) {
            return decideAs(equal, own->imported);
        }
        // Two values of a type with its own `compare` are equal when they
        // compare Equal: Comparable's `==`, called directly. Any other two
        // are equal or not structurally (kexhq/kex#486).
        if (notEqual || node.op == TokenType::EqEq) {
            if (equalByCompare(left) && argMatchesParam(right, left)) {
                return decideAs(equal, nullptr);
            }
            return builtin();
        }
        // `+` and `*` commute: the right type's overload for the left operand,
        // applied to the two swapped (`2 * z` as `z * 2`, kexhq/kex#894).
        const auto through = m_swappedOperatorImports.find(&expr);
        if (const auto swapped = swappedOperatorOverload(
                op, left, right,
                through != m_swappedOperatorImports.end() ? through->second
                                                          : importedCandidates(op, right))) {
            DecidedCall decided{CallKind::Operator, typeToString(right), op};
            decided.swapped = true;
            if (swapped->imported) {
                decided.backendModule = swapped->imported->backendModule;
                decided.function = swapped->imported->backendFunction;
            }
            m_decidedCalls[&expr] = std::move(decided);
            return;
        }
        // Then the built-in operator, and only then a trait's.
        if (!lacksBuiltinOperator(left, op) && !lacksBuiltinOperator(right, op)) {
            return builtin();
        }
        if (traitDeclaresOperator(left, op)) {
            return decideAs(op, nullptr);
        }
        // No built-in, and no overload the left type names that the check
        // could select (`Units.SI`'s `*` on two measures is found when the
        // call is checked, not by the receiver's declarations): the value
        // decides when it runs.
        if (overloadedAnywhere(op)) {
            m_decidedCalls[&expr] = {CallKind::Dispatch, {}, op};
        } else {
            builtin();
        }
    };
    const auto visit = [&](const auto& self, const ast::Expr& expr) -> void {
        if (const auto* node = std::get_if<ast::BinaryOp>(&expr.kind)) {
            decide(expr, *node);
        }
        ast::forEachChild(expr, [&](const ast::ExprPtr& child) {
            if (child) {
                self(self, *child);
            }
        });
    };
    ast::forEachBodyExpr(program, [&](const ast::Expr& expr) { visit(visit, expr); });
    // What a lifted operator stands for (`z.fromNumber(2) - z`) is decided as
    // any operator is: the backends run it in the written one's place.
    for (const auto& [_, lifted] : m_liftedOperators) {
        visit(visit, **lifted);
    }
}

} // namespace kex::semantic

namespace kex::semantic {

// A type variable, a value known only by a trait (`x: Summable`, or a bound
// one), or `This` in a trait's default body: whichever value it is answers.
auto TypeChecker::knownWhenChecked(const TypePtr& type) const -> bool {
    if (std::holds_alternative<TypeVar>(type->kind) ||
        std::holds_alternative<UnknownType>(type->kind) ||
        std::holds_alternative<ConstrainedType>(type->kind)) {
        return false;
    }
    const auto* named = std::get_if<NamedType>(&type->kind);
    return !named || (named->name != names::kThisType && !m_traits.lookup(named->name));
}

// A record or variant type whose `==` is Comparable's, from its own
// `compare`. A type with built-in operators (Binary, String) keeps them, as
// it keeps its `<`: its `compare` is built on them.
auto TypeChecker::equalByCompare(const TypePtr& type) const -> bool {
    return std::holds_alternative<NamedType>(type->kind) &&
           lacksBuiltinOperator(type, std::string(tokenTypeName(TokenType::LessThan))) &&
           traitDeclaresOperator(type, std::string(tokenTypeName(TokenType::EqEq)));
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::dictionaryTypeOf(const ast::Expr& value) const -> std::string {
    const auto found = m_typeMap.find(&value);
    if (found == m_typeMap.end() || !found->second) {
        return {};
    }
    const auto& type = found->second;
    if (std::holds_alternative<TypeVar>(type->kind) ||
        std::holds_alternative<UnknownType>(type->kind) ||
        std::holds_alternative<ConstrainedType>(type->kind)) {
        return {};
    }
    if (const auto* named = std::get_if<NamedType>(&type->kind)) {
        if (m_traits.get(named->name)) {
            return {};
        }
        if (!named->variant.empty()) {
            return named->name;
        }
        // A provider names the type it implements a function for without its
        // arguments (`FileHandle`), so `FileHandle<CanRead, CannotWrite>`
        // must too. Spelled with them, no provider matched, and the
        // dictionary fell back to whichever `read/1` dispatcher came first:
        // with `using FS` that was FS.File.read, which took the handle for
        // a path (kexhq/kex#853).
        if (!named->typeArgs.empty()) {
            return named->name;
        }
    }
    return typeToString(type);
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::declaredTraitOf(const TypePtr& type) const -> std::string {
    const auto resolved = resolve(type);
    std::string name;
    if (const auto* constrained = std::get_if<ConstrainedType>(&resolved->kind)) {
        name = constrained->traitName;
    } else if (const auto* named = std::get_if<NamedType>(&resolved->kind)) {
        name = named->name;
    }
    // A trait some module declares: the numeric constraints are the
    // language's own types, with no dictionary.
    return !isPrimitiveTypeName(name) && m_traits.get(name) ? name : std::string{};
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::traitWrittenAs(const std::string& scope, const std::string& written) const
    -> std::string {
    const auto found = m_writtenTraits.find(writtenKey(scope, written));
    return found == m_writtenTraits.end() ? std::string{} : found->second;
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::startsAtConstant(const ast::Expr& receiver) const -> bool {
    const auto* root = &receiver;
    while (const auto* call = std::get_if<ast::DotCall>(&root->kind)) {
        if (!call->receiver) {
            return false;
        }
        root = call->receiver.get();
    }
    const auto* name = std::get_if<ast::UpperIdentifier>(&root->kind);
    return name && !m_localModules.contains(name->name) && constantType(name->name);
}

// The module constant (a parameterless member) a bare `name` means here, by
// its qualified name: one an enclosing module declares, else none when the
// program declares its own at the top (kexhq/kex#1541), else one a `using`
// in scope brings in, from this program or a unit compiled apart. Of two
// imports, one that lists the name in `only:` wins, as it does for every
// other bare name (resolve_core::mergeImportOrigin, kexhq/kex#1543); two
// plain ones are an ambiguity reported where they are written. "" when the
// name is none.
auto TypeChecker::constantDeclaration(const std::string& name) const -> std::string {
    const auto parameterless = [&](const std::string& key) {
        const auto found = m_userSignatures.find(key);
        return found != m_userSignatures.end() &&
               std::any_of(
                   found->second.begin(), found->second.end(),
                   [](const Signature& signature) { return signature.params.empty(); });
    };
    for (auto scope = m_currentModulePath; !scope.empty();) {
        if (parameterless(kex::mangle::qualify(scope, name))) {
            return scope + "." + name;
        }
        const auto dot = scope.rfind('.');
        scope.resize(dot == std::string::npos ? 0 : dot);
    }
    // The bare-name table holds every module's functions too: the program's
    // own are the ones no module declares.
    if (const auto own = m_userSignatures.find(name);
        own != m_userSignatures.end() &&
        std::ranges::any_of(own->second, [](const Signature& signature) {
            return signature.params.empty() && signature.declaringModule.empty();
        })) {
        return {};
    }
    std::set<std::string> imported;
    for (const auto& module : m_localModules) {
        if (parameterless(kex::mangle::qualify(module, name)) &&
            moduleMemberImported(module, name, true)) {
            imported.insert(module);
        }
    }
    if (m_importedInterfaces) {
        for (const auto& [_, module] : m_importedInterfaces->modules) {
            if (const auto exports = module.exports.find(name); exports != module.exports.end()) {
                for (const auto& function : exports->second) {
                    if (!function.isConstructor && function.signature.params.empty() &&
                        !function.sourceModule.empty() &&
                        moduleMemberImported(function.sourceModule, name, true)) {
                        imported.insert(function.sourceModule);
                    }
                }
            }
        }
    }
    if (imported.empty()) {
        return {};
    }
    const auto listed = [&](const std::string& module) {
        const auto lists = [&](const ImportSelection& import) {
            return import.module == module &&
                   std::ranges::find(import.onlyNames, name) != import.onlyNames.end();
        };
        return std::ranges::any_of(m_declarationImports, lists) ||
               std::ranges::any_of(m_importScopeStack, [&](const auto& frame) {
                   return std::ranges::any_of(frame, lists);
               });
    };
    const auto chosen = std::ranges::find_if(imported, listed);

    return (chosen == imported.end() ? *imported.begin() : *chosen) + "." + name;
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::registerDeclaredAliases(const ast::Program& program) -> void {
    m_declaredAliases.clear();
    m_structuralAliases.clear();
    m_moduleTypeIdentities.clear();
    m_opaqueModuleTypes.clear();
    m_typeDeclaringModules.clear();
    m_topLevelTypeNames.clear();
    m_declaredTypeNames.clear();
    m_reportedUnknownTypes.clear();
    m_reportedTypeSplices.clear();
    m_pendingUnknownTypes.clear();
    m_declarationsRegistered = false;
    kex::collectDeclaredTypeNames(program.items, m_declaredTypeNames);
    kex::collectDeclaredTraitNames(program.items, m_declaredTypeNames);
    m_declaredBeforeMakes = m_declaredTypeNames;
    kex::collectMakeTargetNames(program.items, m_declaredTypeNames);
    kex::forEachTypeDef(program.items, [&](const ast::TypeDef& def, const std::string& module) {
        if (!module.empty()) {
            m_moduleTypeIdentities.insert(module + "." + def.name);
            if (!def.variants) {
                m_opaqueModuleTypes.insert(module + "." + def.name);
            }
            m_typeDeclaringModules.emplace(def.name, module);
        } else {
            m_topLevelTypeNames.insert(def.name);
        }
        if (!def.variants) {
            return;
        }
        // A structural right-hand side (`type Handler = Env -> String`), or
        // the plain name a transparent alias renames (`type Slug = String`):
        // either way no value carries the alias's own name as a tag.
        if (!def.isDistinct && !def.leadingPipe && def.variants->size() == 1 &&
            (*def.variants)[0] &&
            (kex::isTransparentTypeAlias(def) || ast::dispatchNameOf((*def.variants)[0]).empty())) {
            m_structuralAliases[def.name] =
                ast::typeText(*(*def.variants)[0], ast::TypeSpelling::Dispatch);
        }
        if (const auto* target = kex::aliasTarget(def)) {
            m_declaredAliases[def.name] = target;
        }
    });
}

auto TypeChecker::declaredTypeOf(const ast::TypeExpr& type) const -> StructuredType {
    return expandDeclaredAliases(structuredTypeOfDeclared(type), m_declaredAliases);
}

auto TypeChecker::expandDeclared(StructuredType type) const -> StructuredType {
    return expandDeclaredAliases(std::move(type), m_declaredAliases);
}

auto TypeChecker::annotationSpelling(const ast::TypeExpr& type) const -> std::string {
    if (const auto record = m_annotatedRecords.find(&type); record != m_annotatedRecords.end()) {
        return record->second;
    }
    return ast::typeText(type, ast::TypeSpelling::Dispatch);
}

namespace {

// The top-level elements of a parenthesized list that a `->` follows, each
// trimmed: `(A, [B, C]) -> D` is `A` and `[B, C]`, `() -> D` none. Nothing
// when `written` does not start with such a list.
auto parameterList(const std::string& written) -> std::optional<std::vector<std::string>> {
    if (written.empty() || written.front() != '(') {
        return std::nullopt;
    }
    std::vector<std::string> elements;
    std::string current;
    int nested = 0;
    const auto trimmed = [](const std::string& text) {
        const auto first = text.find_first_not_of(' ');
        return first == std::string::npos
                   ? std::string{}
                   : text.substr(first, text.find_last_not_of(' ') - first + 1);
    };
    for (size_t i = 1; i < written.size(); ++i) {
        const char c = written[i];
        if (c == ')' && nested == 0) {
            const auto rest = written.find_first_not_of(' ', i + 1);
            if (rest == std::string::npos || written.compare(rest, 2, "->") != 0) {
                return std::nullopt;
            }
            if (!trimmed(current).empty() || !elements.empty()) {
                elements.push_back(trimmed(current));
            }
            return elements;
        }
        if (c == ',' && nested == 0) {
            elements.push_back(trimmed(current));
            current.clear();
            continue;
        }
        if (c == '(' || c == '[' || c == '{' || (c == '<')) {
            ++nested;
        } else if (c == ')' || c == ']' || c == '}' || (c == '>' && written[i - 1] != '-')) {
            --nested;
        }
        current += c;
    }
    return std::nullopt;
}

// How many parameters a function type's spelling takes: its TOP-LEVEL
// arrows, so `(Env) -> String` is 1 and `(A) -> (B) -> C` is 2.
auto functionTypeArity(const std::string& written) -> int64_t {
    int depth = 0;
    int64_t arrows = 0;
    for (size_t i = 0; i < written.size(); ++i) {
        const char c = written[i];
        if (c == '(' || c == '[' || c == '{' || c == '<') {
            ++depth;
        } else if (c == ')' || c == ']' || c == '}') {
            --depth;
        } else if (c == '>' && !(i && written[i - 1] == '-')) {
            --depth;
        } else if (depth == 0 && c == '-' && i + 1 < written.size() && written[i + 1] == '>') {
            ++arrows;
            ++i;
        }
    }
    // A function of one parameter: as many as its parameter list has, and a
    // sole tuple parameter, `((A, B)) -> C` (how `(A, B) -> C` is printed),
    // is that many, as the checker spreads it for a block
    // (blockParameterTypes) and a lambda `{ |a, b| ... }` takes them. `() ->
    // C` takes none. Counted as one, the clause guard `is_function(F, 1)`
    // refused every such lambda, and the call died `function_clause`
    // (kexhq/kex#1594).
    if (arrows == 1) {
        if (const auto list = parameterList(written)) {
            if (list->size() == 1) {
                if (const auto inner = parameterList(list->front() + " ->");
                    inner && inner->size() > 1) {
                    return static_cast<int64_t>(inner->size());
                }
            }
            return static_cast<int64_t>(list->size());
        }
    }
    return arrows;
}

auto enclosedBy(const std::string& written, char open, char close) -> bool {
    return written.size() >= 2 && written.front() == open && written.back() == close;
}

} // namespace

auto TypeChecker::typeTestOf(const std::string& scope, const std::string& written) const
    -> TypeTest {
    if (const auto owner = m_typeValueOwners.find(written); owner != m_typeValueOwners.end()) {
        return {
            .form = TypeForm::Named,
            .name = kex::names::kTypeRecord,
            .identity = kex::names::kTypeRecord,
            .written = written,
            .writtenIdentity = written,
            .typeValue = owner->second};
    }
    auto test = valueFormOf(scope, written);
    // The type named as written, aliases not followed.
    const auto structural = written.empty() || written.find("->") != std::string::npos ||
                            std::string_view{"[{("}.find(written.front()) != std::string_view::npos;
    if (!structural) {
        test.written = written.substr(0, written.find('<'));
        test.writtenIdentity = typeIdentity(scope, test.written);
    }
    return test;
}

auto TypeChecker::valueFormOf(const std::string& scope, const std::string& written) const
    -> TypeTest {
    if (written.empty() || written == kex::names::kAnyType ||
        !traitWrittenAs(scope, written).empty()) {
        return {};
    }
    // An alias of a type of its own name in a module (`type TimeUnit =
    // TimeUnit.TimeUnit`): its values are the module's type and carry its
    // tags, so `TimeUnit` tests as `TimeUnit.TimeUnit`. Tested as the bare
    // name, an overload on it took every value. The program's own type of
    // that name is not the alias.
    if (const auto base = written.substr(0, written.find('<')); !m_preludeShadows.contains(base)) {
        if (const auto own = aliasedModuleType(base); !own.empty()) {
            return {.form = TypeForm::Named, .name = base, .identity = own};
        }
    }
    // `type Handler = Env -> String` names a SHAPE: no value carries the
    // alias's name. A structural right-hand side is never a bare name, so
    // this recurses at most once. The alias a module's type takes outside it,
    // `type Retry<E> = Retry.Retry<E>`, is spelled `Retry<E>`: the name it
    // renames is its own, so it is not followed.
    if (const auto alias = m_structuralAliases.find(written);
        alias != m_structuralAliases.end() &&
        alias->second.substr(0, alias->second.find('<')) != written) {
        return valueFormOf(scope, alias->second);
    }
    // A function type first: it is parenthesized too.
    if (written.find("->") != std::string::npos) {
        return {.form = TypeForm::Function, .arity = functionTypeArity(written)};
    }
    if (written.rfind("Block<", 0) == 0 && written.back() == '>') {
        return {.form = TypeForm::Block};
    }
    if (enclosedBy(written, '[', ']')) {
        return {.form = TypeForm::List};
    }
    if (enclosedBy(written, '{', '}')) {
        return {.form = TypeForm::Map};
    }
    if (enclosedBy(written, '(', ')')) {
        return {.form = TypeForm::Tuple};
    }
    // Type arguments say nothing about the value's own form.
    if (const auto angle = written.find('<');
        angle != std::string::npos && angle > 0 && written.back() == '>') {
        return valueFormOf(scope, written.substr(0, angle));
    }
    if (written.size() == 1) {
        return {}; // a type parameter, not a type
    }
    return {.form = TypeForm::Named, .name = written, .identity = typeIdentity(scope, written)};
}

// A type a module declares is named by its identity: the nearest enclosing
// module that declares it, else the module that does.
auto TypeChecker::typeIdentity(const std::string& scope, const std::string& name) const
    -> std::string {
    if (name.find('.') != std::string::npos || m_recordFields.count(name)) {
        return name;
    }
    for (auto module = scope; !module.empty();) {
        if (m_moduleTypeIdentities.count(module + "." + name) ||
            m_recordFields.count(module + "." + name)) {
            return module + "." + name;
        }
        const auto dot = module.rfind('.');
        module.resize(dot == std::string::npos ? 0 : dot);
    }
    // Outside the modules that declare one, the top-level type of that name
    // is meant: the prelude's `ParseError<T>` beside `Parsing.ParseError`
    // resolved to Parsing's, so BEAM dispatched `NoDigits(2).message` on
    // Parsing's constructors and found none.
    if (m_topLevelTypeNames.count(name)) {
        return name;
    }
    if (const auto declaring = m_typeDeclaringModules.find(name);
        declaring != m_typeDeclaringModules.end()) {
        return declaring->second + "." + name;
    }
    return name;
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::joinElementType(TypePtr joined, const TypePtr& next, int firstOwnVar) -> TypePtr {
    // Nothing joined yet (a literal starts from unknown): the first element's
    // type is the start, a letter of the function's own included.
    if (std::holds_alternative<UnknownType>(resolve(joined)->kind)) {
        return next;
    }
    if (isUndetermined(joined) || isUndetermined(next)) {
        return joinBranchType(joined, next, firstOwnVar);
    }
    const bool nextPermissive = std::holds_alternative<FuncType>(next->kind);
    if (nextPermissive || std::holds_alternative<FuncType>(joined->kind)) {
        return joined;
    }
    // Elements join as a conditional's branches do: different types into their
    // union, never into a trait they share. `[Circle {…}, Square {…}]` is
    // `[Circle | Square]`, and a shared function still works on it, because a
    // union has a trait when every member does. Picking a shared trait took the
    // first in iteration order, needed a list of traits never to pick (`1` and
    // `"a"` are both Blankable), and rejected the literal where a
    // `[Circle | Square]` was asked for.
    return joinBranchType(joined, next, firstOwnVar);
}

auto TypeChecker::joinBranchType(const TypePtr& joined, const TypePtr& next, int firstOwnVar) const
    -> TypePtr {
    const auto a = resolve(joined);
    const auto b = resolve(next);
    if (std::holds_alternative<NeverType>(b->kind)) {
        return a;
    }
    if (std::holds_alternative<NeverType>(a->kind)) {
        return b;
    }
    // A letter of the function being checked is a known type, not a hole:
    // `then x else None` for `x: A` is `A` or an optional, never `A?`.
    const auto rigid = [&](const TypePtr& type) {
        const auto id = typeVariableId(type);
        return id && m_rigidVars.contains(*id);
    };
    if (rigid(a) || rigid(b)) {
        if (argMatchesParam(b, a)) {
            return a;
        }
        if (argMatchesParam(a, b)) {
            return b;
        }
        return unionOf(a, b);
    }
    // A variable from before the join is a value still being inferred, not a
    // hole: it stays in the result (joinBranchType's `firstOwnVar`).
    const auto borrowed = [&](const TypePtr& type) {
        const auto* var = std::get_if<TypeVar>(&type->kind);
        return var && isInferenceVariable(*var) && var->id < firstOwnVar;
    };
    if (isUndetermined(a)) {
        return borrowed(a) && !std::holds_alternative<UnknownType>(b->kind) ? unionOf(a, b) : b;
    }
    if (isUndetermined(b)) {
        return borrowed(b) && !std::holds_alternative<UnknownType>(a->kind) ? unionOf(a, b) : a;
    }
    if (auto sibling = siblingConstructorJoin(a, b)) {
        return sibling;
    }
    if (auto known = moreKnownBranch(a, b)) {
        return known;
    }
    if (auto known = moreKnownBranch(b, a)) {
        return known;
    }
    // One type applied twice, each with holes the other fills: `Error("x")`
    // is `Result<T0, String>` and `Ok(4)` is `Result<Integer, T5>`, so
    // `[Error("x"), Ok(4)]` is `[Result<Integer, String>]` in either order
    // (kexhq/kex#1167). Each argument joins as a branch does; an argument the
    // two disagree on (a join that is neither of them) leaves it to the rules
    // below.
    if (const auto* l = std::get_if<NamedType>(&a->kind)) {
        const auto* r = std::get_if<NamedType>(&b->kind);
        if (r && l->name == r->name && l->variant == r->variant &&
            l->shadowsPrelude == r->shadowsPrelude && !l->typeArgs.empty() &&
            l->typeArgs.size() == r->typeArgs.size() && containsUnsolved(resolvedThroughout(a)) &&
            containsUnsolved(resolvedThroughout(b))) {
            std::vector<TypePtr> arguments;
            for (std::size_t i = 0; i < l->typeArgs.size(); ++i) {
                auto joined = resolve(joinBranchType(l->typeArgs[i], r->typeArgs[i], firstOwnVar));
                if (!typesEqual(joined, resolve(l->typeArgs[i])) &&
                    !typesEqual(joined, resolve(r->typeArgs[i]))) {
                    break;
                }
                arguments.push_back(std::move(joined));
            }
            if (arguments.size() == l->typeArgs.size()) {
                auto filled = std::make_shared<Type>(*a);
                std::get<NamedType>(filled->kind).typeArgs = std::move(arguments);
                return filled;
            }
        }
    }
    // The wider of two that fit, whichever came first: the then-branch's type
    // used to win, so `c then n else x` (Integer, Number) was an Integer and
    // `c then x else n` a Number.
    if (argMatchesParam(b, a)) {
        return a;
    }
    if (argMatchesParam(a, b)) {
        return b;
    }
    const auto isVoid = [](const TypePtr& type) { return typesEqual(type, Type::voidType()); };
    if (isVoid(a) || isVoid(b)) {
        return Type::voidType(); // a branch without a value: the conditional has none
    }
    return unionOf(a, b);
}

auto TypeChecker::joinedReturns(
    const TypePtr& bodyType,
    const std::vector<ast::ExprPtr>& body,
    const std::vector<std::pair<const ast::Expr*, TypePtr>>& returns,
    int firstOwnVar) const -> TypePtr {
    const ast::Expr* last = body.empty() ? nullptr : body.back().get();
    auto joined = bodyType;
    for (const auto& [returned, type] : returns) {
        // A `return` ending the body is its last value already.
        if (returned != last && type) {
            joined = joinBranchType(joined, type, firstOwnVar);
        }
    }
    return joined;
}

auto TypeChecker::branchCheckTarget(const TypePtr& expected) const -> TypePtr {
    if (!expected || typesEqual(resolve(expected), Type::voidType())) {
        return nullptr;
    }
    return expected;
}

auto TypeChecker::joinBranches(
    const std::vector<Branch>& branches, const TypePtr& expected, int firstOwnVar) -> TypePtr {
    if (expected) {
        for (const auto& branch : branches) {
            const auto type = resolve(branch.type);
            if (std::holds_alternative<NeverType>(type->kind) ||
                (isUndetermined(type) &&
                 !(typeVariableId(type) && m_rigidVars.contains(*typeVariableId(type))))) {
                continue;
            }
            if (!argMatchesParam(type, expected) &&
                !(branch.value && literalCoercesTo(*branch.value, expected))) {
                typeMismatch(branch.location, expected, type);
            } else {
                fillBranchHoles(type, expected, firstOwnVar);
                if (branch.value) {
                    settleLiterals(*branch.value, expected);
                }
            }
        }
        return expected;
    }
    TypePtr joined = Type::never();
    for (const auto& branch : branches) {
        joined = joinBranchType(joined, branch.type, firstOwnVar);
    }
    if (!branches.empty()) {
        reportIndistinguishable(joined, branches.front().location);
    }
    for (const auto& branch : branches) {
        fillBranchHoles(branch.type, joined, firstOwnVar);
    }
    return joined;
}

auto TypeChecker::fillBranchHoles(const TypePtr& branch, const TypePtr& result, int firstOwnVar)
    -> void {
    const auto type = resolve(branch);
    if (!result || std::holds_alternative<TypeVar>(type->kind)) {
        return;
    }
    const auto through = resolvedThroughout(type);
    if (!containsUnsolved(through)) {
        return;
    }
    // A variable from before the branch is someone else's: a callee's letter
    // reached before its signature was generalized, a parameter still being
    // inferred. Binding it here would decide that for every other use.
    const bool borrowed = anyType(
        through,
        [&](const TypePtr& part) {
            const auto* var = std::get_if<TypeVar>(&part->kind);
            return var && isInferenceVariable(*var) && var->id < firstOwnVar;
        },
        NullType::Unknown);
    if (!borrowed) {
        unify(type, result, /*bindRight=*/false);
    }
}

auto TypeChecker::unionOf(const TypePtr& a, const TypePtr& b) -> TypePtr {
    std::vector<TypePtr> members;
    const auto add = [&](const TypePtr& type) {
        if (std::none_of(members.begin(), members.end(), [&](const TypePtr& held) {
                return typesEqual(held, type);
            })) {
            members.push_back(type);
        }
    };
    for (const auto& side : {a, b}) {
        if (const auto* existing = std::get_if<UnionType>(&side->kind)) {
            for (const auto& member : existing->members) {
                add(member);
            }
        } else {
            add(side);
        }
    }
    if (members.size() == 1) {
        return members.front();
    }
    return std::make_shared<Type>(Type{UnionType{std::move(members)}});
}

auto TypeChecker::checkNeverEqual(const TypePtr& lhs, const TypePtr& rhs, SourceLocation loc)
    -> void {
    const auto wrapper = [](const TypePtr& t) -> std::string {
        if (std::holds_alternative<OptionalType>(t->kind)) {
            return "Optional";
        }
        const auto* named = std::get_if<NamedType>(&t->kind);
        return named && (named->name == kex::names::kOptionalType ||
                         named->name == kex::names::kResultType)
                   ? named->name
                   : std::string{};
    };
    // A value whose type is settled and is no Optional or Result: not open,
    // not a trait (or a union) an Optional could be one of.
    const auto settled = [&](const TypePtr& t) {
        const auto* named = std::get_if<NamedType>(&t->kind);
        return !containsOpenType(t) && wrapper(t).empty() && !(named && isTrait(named->name)) &&
               !std::holds_alternative<UnionType>(t->kind);
    };
    const auto left = wrapper(lhs), right = wrapper(rhs);
    // What `t` holds when it is the Optional or the Result, null when that
    // is not known.
    const auto held = [](const TypePtr& t) -> TypePtr {
        if (const auto* optional = std::get_if<OptionalType>(&t->kind)) {
            return optional->inner;
        }
        const auto* named = std::get_if<NamedType>(&t->kind);
        return named && !named->typeArgs.empty() ? named->typeArgs.front() : nullptr;
    };
    // One side wraps a value the other is not: a hint to wrap or unwrap,
    // unless what it wraps could not equal the other side either. Of an
    // Optional and a Result, either may be the one inside the other:
    // `[Ok(1)].first == Ok(1)`.
    const auto wraps = [&](const std::string& kind, const TypePtr& wrapped, const TypePtr& other) {
        if (kind.empty()) {
            return false;
        }
        const auto inner = held(wrapped);
        if (inner && !mayEqual(resolve(inner), other)) {
            return false;
        }
        error(
            diag::Code::WrappedNeverEqual, loc,
            {{"left", typeToString(lhs)},
             {"right", typeToString(rhs)},
             {"constructor", kind == kex::names::kOptionalType ? "Just" : "Ok"}});
        return true;
    };
    const bool bothWrap = !left.empty() && !right.empty();
    if (left != right && (bothWrap || settled(left.empty() ? lhs : rhs))) {
        if (!wraps(left, lhs, rhs) && !wraps(right, rhs, lhs)) {
            error(
                diag::Code::UnrelatedNeverEqual, loc,
                {{"left", typeToString(lhs)}, {"right", typeToString(rhs)}});
        }
        return;
    }
    if (!mayEqual(lhs, rhs)) {
        error(
            diag::Code::UnrelatedNeverEqual, loc,
            {{"left", typeToString(lhs)}, {"right", typeToString(rhs)}});
    }
}

auto TypeChecker::mayEqual(const TypePtr& lhs, const TypePtr& rhs) const -> bool {
    // Whether a value of `lhs` could equal one of `rhs` (kexhq/kex#773,
    // kexhq/kex#1100). Anything open, a trait or a union a value of the other
    // side could be, a function, and a type declaring its own `==` may; so
    // may two scalars of the numeric tower (`0 == 0.0`) and a Char against a
    // String (`c == "e"` is false by design). Otherwise the two must have the
    // same shape, part by part: `[2] == 2`, `[1] == ["1"]` and a `[Char]`
    // against a String never are.
    const auto open = [&](const TypePtr& t) {
        const auto* named = std::get_if<NamedType>(&t->kind);
        const auto* bound = std::get_if<ConstrainedType>(&t->kind);
        const auto* primitive = std::get_if<PrimitiveType>(&t->kind);
        return std::holds_alternative<TypeVar>(t->kind) ||
               std::holds_alternative<UnknownType>(t->kind) ||
               std::holds_alternative<NeverType>(t->kind) ||
               std::holds_alternative<UnionType>(t->kind) ||
               std::holds_alternative<IntersectionType>(t->kind) ||
               std::holds_alternative<FuncType>(t->kind) ||
               std::holds_alternative<TypeApp>(t->kind) ||
               (primitive && primitive->kind == PrimitiveType::Void) ||
               (bound && !primitiveNumberTrait(bound->traitName)) ||
               (named && isTrait(named->name)) || (named && declaresOperatorFor(t, "=="));
    };
    if (open(lhs) || open(rhs)) {
        return true;
    }
    // An Optional is never a value of another shape: `[Just(1)] == [1]`.
    const auto optionalInner = [](const TypePtr& t) -> TypePtr {
        if (const auto* optional = std::get_if<OptionalType>(&t->kind)) {
            return optional->inner;
        }
        const auto* named = std::get_if<NamedType>(&t->kind);
        return named && named->name == kex::names::kOptionalType && named->typeArgs.size() == 1
                   ? named->typeArgs.front()
                   : nullptr;
    };
    const auto leftInner = optionalInner(lhs), rightInner = optionalInner(rhs);
    if (leftInner || rightInner) {
        return leftInner && rightInner && mayEqual(resolve(leftInner), resolve(rightInner));
    }
    const auto number = [](const TypePtr& t) {
        return isNumericType(t) || std::holds_alternative<ConstrainedType>(t->kind);
    };
    const auto* leftPrimitive = std::get_if<PrimitiveType>(&lhs->kind);
    const auto* rightPrimitive = std::get_if<PrimitiveType>(&rhs->kind);
    if (number(lhs) || number(rhs)) {
        return number(lhs) && number(rhs);
    }
    if (leftPrimitive || rightPrimitive) {
        const auto textual = [](const PrimitiveType* p) {
            return p && (p->kind == PrimitiveType::Char || p->kind == PrimitiveType::String);
        };
        return leftPrimitive && rightPrimitive &&
               (leftPrimitive->kind == rightPrimitive->kind ||
                (textual(leftPrimitive) && textual(rightPrimitive)));
    }
    const auto part = [&](const TypePtr& a, const TypePtr& b) {
        return !a || !b || mayEqual(resolve(a), resolve(b));
    };
    if (const auto* l = std::get_if<ListType>(&lhs->kind)) {
        const auto* r = std::get_if<ListType>(&rhs->kind);
        return r && part(l->element, r->element);
    }
    if (const auto* l = std::get_if<MapType>(&lhs->kind)) {
        const auto* r = std::get_if<MapType>(&rhs->kind);
        return r && part(l->key, r->key) && part(l->value, r->value);
    }
    if (const auto* l = std::get_if<TupleType>(&lhs->kind)) {
        const auto* r = std::get_if<TupleType>(&rhs->kind);
        if (!r || l->elements.size() != r->elements.size()) {
            return false;
        }
        for (std::size_t i = 0; i < l->elements.size(); ++i) {
            if (!part(l->elements[i], r->elements[i])) {
                return false;
            }
        }
        return true;
    }
    if (const auto* l = std::get_if<NamedType>(&lhs->kind)) {
        const auto* r = std::get_if<NamedType>(&rhs->kind);
        if (std::holds_alternative<RecordType>(rhs->kind)) {
            return true;
        }
        if (!r) {
            return false;
        }
        if (!sameNamedType(*l, *r)) {
            return false;
        }
        if (l->typeArgs.size() != r->typeArgs.size()) {
            return true;
        }
        for (std::size_t i = 0; i < l->typeArgs.size(); ++i) {
            if (!part(l->typeArgs[i], r->typeArgs[i])) {
                return false;
            }
        }
        return true;
    }
    if (std::holds_alternative<RecordType>(lhs->kind)) {
        return std::holds_alternative<RecordType>(rhs->kind) ||
               std::holds_alternative<NamedType>(rhs->kind);
    }
    return true;
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::literalOutsideSet(const ast::Expr& value, const TypePtr& expected) const -> bool {
    const auto bare = [](std::string name) {
        if (!name.empty() && name.front() == ':') {
            name.erase(0, 1);
        }
        return name;
    };
    // The literal written, and the kind of value it is: an atom (`:mass`) or
    // an Integer (`2`, which selects `let ^(2)` over `let ^(3)`).
    std::string written;
    PrimitiveType::Kind kind{};
    if (const auto* atom = std::get_if<ast::AtomLiteral>(&value.kind)) {
        written = bare(atom->name);
        kind = PrimitiveType::Atom;
    } else if (const auto* integer = std::get_if<ast::IntLiteral>(&value.kind)) {
        written = integer->value;
        kind = PrimitiveType::Integer;
    }
    if (written.empty() || !expected) {
        return false;
    }
    // The literals `expected` admits, when it is a set of them and nothing else.
    std::vector<std::string> admitted;
    const auto member = [&](const TypePtr& type) {
        const auto* primitive = std::get_if<PrimitiveType>(&type->kind);
        if (!primitive || primitive->kind != kind || primitive->literal.empty()) {
            return false;
        }
        admitted.push_back(bare(primitive->literal));
        return true;
    };
    const auto resolved = resolve(expected);
    if (const auto* union_ = std::get_if<UnionType>(&resolved->kind)) {
        for (const auto& option : union_->members) {
            if (!option || !member(resolve(option))) {
                return false;
            }
        }
    } else if (!member(resolved)) {
        return false;
    }
    return std::find(admitted.begin(), admitted.end(), written) == admitted.end();
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::tryPayload(const TypePtr& operand) const -> TypePtr {
    const auto resolved = resolve(operand);
    if (const auto* optional = std::get_if<OptionalType>(&resolved->kind)) {
        return optional->inner;
    }
    if (const auto* named = std::get_if<NamedType>(&resolved->kind);
        named && !named->typeArgs.empty() &&
        (named->name == kex::names::kOptionalType || named->name == kex::names::kResultType)) {
        return named->typeArgs[0];
    }
    return nullptr;
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::overloadsTake(
    const std::vector<const Signature*>& candidates, std::size_t position) const -> TypePtr {
    std::vector<TypePtr> taken;
    for (const auto* candidate : candidates) {
        if (position >= candidate->params.size()) {
            return nullptr;
        }
        const auto param = resolve(candidate->params[position]);
        // A generic or open parameter takes anything: no union says it.
        if (!isConcreteValue(param)) {
            return nullptr;
        }
        if (std::none_of(taken.begin(), taken.end(), [&](const TypePtr& held) {
                return typesEqual(held, param);
            })) {
            taken.push_back(param);
        }
    }
    if (taken.empty()) {
        return nullptr;
    }
    if (taken.size() == 1) {
        return taken.front();
    }
    return std::make_shared<Type>(Type{UnionType{std::move(taken)}});
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::unionArgumentCovered(
    const std::vector<const Signature*>& candidates, const std::vector<TypePtr>& argTypes) const
    -> std::optional<TypePtr> {
    for (size_t i = 0; i < argTypes.size(); ++i) {
        const auto* unionArg = std::get_if<UnionType>(&resolve(argTypes[i])->kind);
        if (!unionArg) {
            continue;
        }
        std::vector<TypePtr> results;
        const bool covered = std::all_of(
            unionArg->members.begin(), unionArg->members.end(), [&](const TypePtr& member) {
                for (const auto* candidate : candidates) {
                    // A generic parameter is one type for the whole call, so
                    // it takes the union whole or not at all: `M<Integer>`
                    // is not Optional for one member and List for another.
                    if (i < candidate->params.size() &&
                        containsOpenType(resolve(candidate->params[i]))) {
                        continue;
                    }
                    bool takes = true;
                    for (size_t j = 0; takes && j < argTypes.size() && j < candidate->params.size();
                         ++j) {
                        takes = argMatchesParam(
                            j == i ? resolve(member) : resolve(argTypes[j]),
                            resolve(candidate->params[j]));
                    }
                    if (takes) {
                        results.push_back(resolve(candidate->result));
                        return true;
                    }
                }
                return false;
            });
        if (!covered) {
            continue;
        }
        const bool oneResult = std::all_of(results.begin(), results.end(), [&](const TypePtr& r) {
            return typesEqual(r, results.front());
        });
        return oneResult ? results.front() : Type::unknown();
    }
    return std::nullopt;
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::moreKnownBranch(const TypePtr& held, const TypePtr& next) const -> TypePtr {
    const auto heldType = resolvedThroughout(held);
    const auto nextType = resolvedThroughout(next);
    // Only a hole counts, not a bound: `Number` beside `Integer` is the wider
    // type, not a less known one, and preferring the Integer typed a branch
    // that could be a Float as an Integer.
    if (!containsUnsolved(heldType) || containsUnsolved(nextType)) {
        return nullptr;
    }
    // Of a union, `next` completes the members it matches and no other: `1,
    // None` is `Integer | T?`, and `Just(3)` beside them makes that `Integer |
    // Integer?`. Taken whole, it left the `1` out of the type.
    if (const auto* either = std::get_if<UnionType>(&heldType->kind)) {
        TypePtr completed;
        bool filled = false;
        for (const auto& member : either->members) {
            const bool completes = containsUnsolved(member) && argMatchesParam(nextType, member) &&
                                   argMatchesParam(member, nextType);
            filled = filled || completes;
            const auto& part = completes ? nextType : member;
            completed = completed ? unionOf(completed, part) : part;
        }
        return filled ? completed : nullptr;
    }
    // Both ways, so that nothing `held` has is lost further in: `[Integer |
    // T?]` is not less known than `[Integer?]`.
    return argMatchesParam(nextType, heldType) && argMatchesParam(heldType, nextType) ? nextType
                                                                                      : nullptr;
}

} // namespace kex::semantic
