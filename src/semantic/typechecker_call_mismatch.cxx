// Checking a call (TypeChecker::checkCallCore): what is reported when no function takes the arguments.
#include "../common/mangle.hxx"
#include "typechecker.hxx"
#include "typechecker_call.hxx"
#include "typechecker_internal.hxx"
#include "analyzer.hxx"
#include "../common/source_name.hxx"
#include <algorithm>
#include <unordered_set>
#include <utility>

namespace kex::semantic {

using namespace kex::semantic::detail;

auto TypeChecker::reportArityMismatch(CallSite& site) -> TypePtr {
    // A receiver whose type is not known proves nothing about arity. The NamedType permissive guard
    // above never sees these, so without this an unrelated same-named function anywhere in the
    // prelude turns every gradual field read into an error: `e.value` on the `Error(e)` of
    // `Integer.parse` (a ParseError field) was reported as a bad call to OptionParser's `value/2`
    // the moment OptionParser joined the prelude. Only a receiver: in a module's function called by
    // its qualified name (`Type.fieldValues(value, 0)`), the first argument is an argument like the
    // rest, and an extra one is an error whatever its type. An `Any` let the call through to fail
    // at run time. Only a name some record has a field of may be such a read: `to` is none, so
    // `message.to()` on a received message takes no form of `to`, and failed at run time (found by
    // `make fuzz-metamorphic`).
    if (site.isDotCall && !site.argTypes.empty() && !kex::mangle::hasScope(site.name)) {
        auto receiver = resolve(site.argTypes.front());
        if (isUndetermined(receiver) && someRecordHasField(site.name)) {
            return Type::unknown();
        }
        // No candidate takes this receiver at any arity: the function is undefined for it, as the
        // check of the whole program says. Its argument count was blamed instead, against an
        // unrelated same-named function (`running.localAddress` with Net.HTTP's out of scope: a
        // mock's two-argument one).
        if (std::none_of(site.sigs->begin(), site.sigs->end(), [&](const Signature& signature) {
                return !signature.params.empty() &&
                       argMatchesParam(receiver, signature.params.front());
            })) {
            if (const auto module = hiddenOptInModule(site.name, receiver); !module.empty()) {
                error(
                    diag::Code::ReceiverFunctionNotUsed, site.loc,
                    {{"name", sourceName(site.name)},
                     {"receiver", typeToString(receiver)},
                     {"module", module}});
            } else {
                error(
                    diag::Code::UndefinedFunctionFor, site.loc,
                    {{"name", sourceName(site.name)}, {"receiver", typeToString(receiver)}});
            }
            return Type::unknown();
        }
    }
    // A bare call whose only candidates are other types' functions, offered through UFCS, none
    // taking its first argument as their receiver: no function of that name is in scope.
    // `printLine("a")` was blamed for its argument count against a type's two-parameter
    // `printLine`.
    if (!site.isDotCall && !site.argTypes.empty() && !kex::mangle::hasScope(site.name) &&
        !site.hasUser && site.throughReceiverOnly == site.sigs->size() &&
        std::none_of(site.sigs->begin(), site.sigs->end(), [&](const Signature& signature) {
            return !signature.params.empty() &&
                   argMatchesParam(resolve(site.argTypes.front()), signature.params.front());
        })) {
        error(diag::Code::UndefinedFunction, site.loc, {{"name", sourceName(site.name)}});
        return Type::unknown();
    }
    error(
        diag::Code::WrongArgumentCount, site.loc,
        {{"name", sourceName(site.name)},
         {"expected", std::to_string((*site.sigs)[0].params.size())},
         {"actual", std::to_string(site.argTypes.size())}});
    // A slot's declared result is not what calling it answers (a Result, or an Optional), so it
    // would blame what is chained on the call: `this.add().or(0)` was an `or` taking no Integer
    // too.
    if (site.isDotCall && !site.argTypes.empty() &&
        servingSlotWaits(site.argTypes[0], site.name).has_value()) {
        return Type::unknown();
    }
    return (*site.sigs)[0].result;
}

auto TypeChecker::reportMismatch(CallSite& site) -> TypePtr {
    // A union argument the overloads cover member by member: each member has one that takes it, so
    // the value picks the clause when the call runs. No single overload takes the whole union,
    // which is why nothing matched above (kexhq/kex#647).
    if (const auto covered = unionArgumentCovered(site.arityMatches, site.argTypes)) {
        if (site.callExpr) {
            decideDispatch(site.callExpr, site.name);
        }
        return *covered;
    }

    // Zero matches with at least one arity match: find the first
    // mismatching argument against the first arity-matching candidate for
    // the headline message, then list every candidate signature tried,
    // Elm-style. Prefer a concrete sig that agrees on the receiver over a
    // vacuous or foreign-receiver one for error reporting.
    //
    // Before any of that: a make-block function of this name whose receiver
    // accepts the call's first argument answers this call on both backends,
    // even though its signature is only registered once its definition is
    // reached — a sibling defined lower in the block (a `private do` helper
    // is the usual shape) is missing from the candidates above, and the
    // mismatch would be reported against an unrelated import that happens
    // to own the name. The runtime dispatches to the block's own function;
    // the checker must not reject what the backends run (kexhq/kex#292).
    if (!site.argTypes.empty()) {
        if (auto owners = m_makeFunctionReceivers.find(site.name);
            owners != m_makeFunctionReceivers.end()) {
            auto receiverArg = resolve(site.argTypes.front());
            // Only when the block's own signature is genuinely missing from `arityMatches` — the
            // registration-order gap this exists for. Once it IS registered, it is already one of
            // the candidates just rejected on the merits, and must report the same argument-type
            // error it always did rather than being waved through by receiver alone
            // (`5.describe(42)` on `make Int do describe :> String -> String ... end`). A generic
            // receiver (`Qty<A>` for `make Qty<D>`) takes the argument without being equal to it:
            // `q2.plus(q3)` with two different `D`s was waved through.
            const auto takesReceiver = [&](const Signature& sig) {
                if (sig.params.empty()) {
                    return false;
                }
                const auto candidate = resolve(sig.params.front());
                if (typesEqual(candidate, receiverArg)) {
                    return true;
                }
                const auto* own = std::get_if<NamedType>(&candidate->kind);
                const auto* given = std::get_if<NamedType>(&receiverArg->kind);
                return own && given && own->name == given->name &&
                       argMatchesParam(receiverArg, candidate);
            };
            bool receiverAlreadyCandidate = std::any_of(
                site.arityMatches.begin(), site.arityMatches.end(),
                [&](const Signature* sig) { return takesReceiver(*sig); });
            // Registered but not among `arityMatches`, because it does not take these arguments, is
            // no gap either: `255.to(String, radix: "x")` beside a program's own `to(String, fmt:
            // Fmt)` was waved through as Unknown, and BEAM then failed with badarg. Only one that
            // refuses them counts: a function that would take the call but is merely out of the
            // candidates' reach (a `make Outer.Tcp.Conn` inside `module Outer`, called from `main`)
            // is still the gap.
            const auto refuses = [&](const Signature& sig) {
                if (!takesReceiver(sig)) {
                    return false;
                }
                if (sig.params.size() != site.argTypes.size()) {
                    return true;
                }
                for (size_t i = 1; i < site.argTypes.size(); ++i) {
                    if (!argMatchesParam(site.argTypes[i], resolve(sig.params[i]))) {
                        return true;
                    }
                }
                return false;
            };
            if (const auto registered = m_receiverSignatures.find(site.name);
                registered != m_receiverSignatures.end()) {
                receiverAlreadyCandidate =
                    receiverAlreadyCandidate ||
                    std::any_of(registered->second.begin(), registered->second.end(), refuses);
            }
            // The block's function must also take this many arguments: `this.sum()` against `let
            // sum(books)` is no call to it, and waving it through let the backends pick different
            // functions.
            bool arityFits = true;
            if (auto arities = m_makeFunctionArities.find(site.name);
                arities != m_makeFunctionArities.end() && !arities->second.empty()) {
                arityFits = std::any_of(
                    arities->second.begin(), arities->second.end(), [&](const auto& range) {
                        return site.argTypes.size() >= range.first &&
                               site.argTypes.size() <= range.second;
                    });
            }
            if (!receiverAlreadyCandidate && arityFits) {
                for (const auto& owner : owners->second) {
                    if (argMatchesParam(receiverArg, resolve(owner))) {
                        return Type::unknown();
                    }
                }
            }
        }
    }
    // A trait default as the trait itself declares it (`Enumerable -> (T -> Bool) -> [T]`, from the
    // prelude's interface or the trait's own check) whose element type is still unbound (`Unknown`)
    // is the template each implementing type gets its own copy of, not a candidate. One whose types
    // are all written (`Showable -> Type<String> -> String?`) is.
    auto isVacuousSig = [&](const Signature* sig) {
        if (!sig->params.empty()) {
            const auto receiver = resolve(sig->params.front());
            if (isThisPlaceholder(receiver)) {
                return true;
            }
            const bool unbound =
                std::any_of(sig->params.begin() + 1, sig->params.end(), mentionsUnknownParam);
            if (const auto* bound = std::get_if<ConstrainedType>(&receiver->kind);
                unbound && bound) {
                if (const auto* trait = m_traits.get(bound->traitName);
                    trait && std::find(
                                 trait->defaultFunctions.begin(), trait->defaultFunctions.end(),
                                 site.name) != trait->defaultFunctions.end()) {
                    return true;
                }
            }
        }
        return std::none_of(sig->params.begin(), sig->params.end(), [&](const TypePtr& p) {
            return parameterKind(p) == ParameterKind::Concrete;
        });
    };
    // When NO candidate agrees on the receiver — `Result<Date, _>.iso`, where every `iso` belongs
    // to some other type — the loop below never fires and the headline names whatever was
    // registered first. That is registration order, so adding an unrelated overload anywhere in the
    // prelude silently rewrote the message. Fall back to the same ordering the listing uses.
    auto signatureOrder = [](const Signature* a, const Signature* b) {
        if (a->params.size() != b->params.size()) {
            return a->params.size() < b->params.size();
        }
        for (size_t i = 0; i < a->params.size(); ++i) {
            auto left = typeToString(a->params[i]);
            auto right = typeToString(b->params[i]);
            if (left != right) {
                return left < right;
            }
        }
        return typeToString(a->result) < typeToString(b->result);
    };
    // Among the candidates that could plausibly have been meant, headline the one the call comes
    // CLOSEST to: fewest arguments that do not fit, ties broken by the listing's own order. Taking
    // the first acceptable candidate in registration order — which this used to do — put the
    // message back at the mercy of what the prelude happens to declare: adding `Set.add` made
    // `add("oops", 1)` on a user's own `add : Integer -> Integer -> Integer` report "expects
    // argument 1 to be Set<A>".
    auto mismatchCount = [&](const Signature* sig) {
        size_t count = 0;
        for (size_t i = 0; i < sig->params.size() && i < site.argTypes.size(); ++i) {
            if (!argumentFits(site, i, sig->params[i])) {
                ++count;
            }
        }
        return count;
    };
    const Signature* firstPtr = nullptr;
    size_t fewestMismatches = 0;
    for (const auto* am : site.arityMatches) {
        if (isVacuousSig(am)) {
            continue;
        }
        if (site.isDotCall && !am->params.empty() && !argumentFits(site, 0, am->params[0])) {
            continue;
        }
        const auto mismatches = mismatchCount(am);
        if (!firstPtr || mismatches < fewestMismatches ||
            (mismatches == fewestMismatches && signatureOrder(am, firstPtr))) {
            firstPtr = am;
            fewestMismatches = mismatches;
        }
    }
    // When NO candidate qualifies, the listing's order is the only principled answer left — see the
    // comment above `signatureOrder`.
    if (!firstPtr) {
        firstPtr =
            *std::min_element(site.arityMatches.begin(), site.arityMatches.end(), signatureOrder);
    }
    const Signature& first = *firstPtr;
    // Which argument is off, when one can be named, and its position.
    std::optional<diag::Args> argumentOff;
    std::size_t offIndex = 0;
    // Only the arguments passed: a defaulted parameter may have none.
    for (size_t i = 0; i < first.params.size() && i < site.argTypes.size(); i++) {
        if (!argumentFits(site, i, first.params[i])) {
            auto* constrained = std::get_if<ConstrainedType>(&first.params[i]->kind);
            std::string expected =
                constrained ? constrained->traitName : typeToString(first.params[i]);
            argumentOff = diag::Args{
                {"index", std::to_string(i + 1)},
                {"expected", expected},
                {"actual", typeToString(resolvedThroughout(site.argTypes[i]))}};
            offIndex = i;
            break;
        }
    }
    if (!argumentOff) {
        if (const auto clash = genericConflictAt(site, first)) {
            // An argument a dedicated check already rejected (`or` given a block, a deferred reply
            // of the wrong type) is reported once.
            if (m_diagnostics &&
                std::any_of(m_diagnostics->begin(), m_diagnostics->end(), [&](const Diagnostic& d) {
                    return d.level == Diagnostic::Level::Error &&
                           d.location.line == site.loc.line && d.location.file == site.loc.file;
                })) {
                return first.result;
            }
            offIndex = clash->first;
            argumentOff = diag::Args{
                {"index", std::to_string(clash->first + 1)},
                {"expected", typeToString(resolve(clash->second))},
                {"actual", typeToString(site.argTypes[clash->first])}};
        }
    }

    std::string signatures;
    // Vacuous candidates (params all TypeVar/Unknown/trait bounds — e.g. an unannotated trait
    // default function) add noise to the listing when concrete candidates exist; show them only
    // when they are all we have.
    auto sortedSigs = *site.sigs;
    std::stable_sort(
        sortedSigs.begin(), sortedSigs.end(), [](const Signature& a, const Signature& b) {
            if (a.params.size() != b.params.size()) {
                return a.params.size() < b.params.size();
            }
            for (size_t i = 0; i < a.params.size(); ++i) {
                auto as = typeToString(a.params[i]), bs = typeToString(b.params[i]);
                if (as != bs) {
                    return as < bs;
                }
            }
            return typeToString(a.result) < typeToString(b.result);
        });
    bool anyConcreteSig = false;
    for (const auto& sig : sortedSigs) {
        if (!isVacuousSig(&sig)) {
            anyConcreteSig = true;
            break;
        }
    }
    // One line per DISTINCT signature. The same overload can be registered more than once — from
    // the prelude interface, from the stdlib source, and again from a merged module — and listing
    // `split : String -> [String]` four times says nothing the first line did not.
    std::unordered_set<std::string> shown;
    for (const auto& sig : sortedSigs) {
        if (anyConcreteSig && isVacuousSig(&sig)) {
            continue;
        }
        // An un-annotated signature this call could not reach is noise, not a suggestion. The
        // stdlib ships capability stand-ins, so `write` also names `Mock.Files -> Any -> Any ->
        // Bool`, and printing that under a 2-argument error told the reader to consider a function
        // taking three (kexhq/kex#143). A CONCRETE overload at another arity still earns its line —
        // `split : String -> [String]` is worth seeing even when the call passed two arguments.
        const std::size_t requiredParams = sig.requiredParams.value_or(sig.params.size());
        const bool arityCannotMatch =
            site.argTypes.size() < requiredParams || site.argTypes.size() > sig.params.size();
        if (arityCannotMatch &&
            std::any_of(sig.params.begin(), sig.params.end(), mentionsUnknownParam)) {
            continue;
        }
        auto rendered = displaySignature(site.name, sig);
        if (!shown.insert(rendered).second) {
            continue;
        }
        signatures += "\n\n" + rendered;
    }
    // `person.name` on a record without a `name` field: no function named `name` takes a Person
    // either, so what is wrong is the field. It was reported as `name` expecting a Weekday, the
    // first unrelated function of that name (the plan's §11, item 9). A qualified name is never a
    // field: `Math.log(z)` on a Complex is an argument `Math.log` does not take, not a field
    // `Math.log` the record lacks (kexhq/kex#895).
    if (argumentOff && site.isDotCall && offIndex == 0 && site.argTypes.size() == 1 &&
        !site.argTypes.empty() && sourceName(site.name).find('.') == std::string::npos) {
        if (const auto* named = std::get_if<NamedType>(&resolve(site.argTypes[0])->kind)) {
            const auto record = findRecordFields(*named);
            if (record != m_recordFields.end() && !record->second.contains(sourceName(site.name))) {
                std::vector<std::string> available;
                for (const auto& [field, fieldType] : record->second) {
                    available.push_back(field);
                }
                std::sort(available.begin(), available.end());
                std::string fields;
                for (const auto& field : available) {
                    fields += (fields.empty() ? "" : ", ") + field;
                }
                const ast::Expr* receiverExpr = !site.argExprs.empty() ? site.argExprs[0] : nullptr;
                if (fields.empty()) {
                    error(
                        diag::Code::RecordHasNoFieldsAtAll,
                        receiverExpr ? receiverExpr->location : site.loc,
                        {{"record", named->name}, {"field", sourceName(site.name)}});
                } else {
                    error(
                        diag::Code::RecordHasNoFieldListed,
                        receiverExpr ? receiverExpr->location : site.loc,
                        {{"record", named->name},
                         {"field", sourceName(site.name)},
                         {"fields", fields}});
                }
                return Type::unknown();
            }
        }
    }
    // A distinct type given for a trait it implements itself.
    if (argumentOff && offIndex < site.argTypes.size() && offIndex < firstPtr->params.size() &&
        !std::holds_alternative<NamedType>(resolve(site.argTypes[offIndex])->kind)) {
        if (const auto trait =
                distinctTraitClash(site.argTypes[offIndex], firstPtr->params[offIndex]);
            !trait.empty()) {
            const auto value = resolve(site.argTypes[offIndex]);
            error(
                diag::Code::DistinctAsTraitValue, site.loc,
                {{"type", typeToString(value)},
                 {"trait", trait},
                 {"backing", typeToString(distinctBacking(value))}});
            return Type::unknown();
        }
    }
    // The value a dot call goes through is an `Any` the program has not narrowed: that is the
    // mistake, not which overload it missed.
    if (argumentOff && site.isDotCall && offIndex == 0 && !site.argTypes.empty()) {
        if (const auto* top = std::get_if<UnknownType>(&resolve(site.argTypes[0])->kind);
            top && top->written) {
            error(diag::Code::AnyNotNarrowed, site.loc, {{"name", sourceName(site.name)}});
            return Type::unknown();
        }
    }
    if (argumentOff) {
        argumentOff->emplace_back("name", sourceName(site.name));
        argumentOff->emplace_back("signatures", signatures);
        // The argument itself, underlined, against the parameter of the function it was passed to,
        // where that is declared in this file.
        const ast::Expr* argument = offIndex < site.argExprs.size() && site.argExprs[offIndex]
                                        ? site.argExprs[offIndex]
                                        : nullptr;
        std::string actual;
        for (const auto& [key, value] : *argumentOff) {
            if (key == "actual") {
                actual = value;
            }
        }
        error(
            diag::Code::NoOverloadArgumentMismatch, argument ? argument->location : site.loc,
            std::move(*argumentOff));
        if (argument) {
            const ast::Param* param = nullptr;
            if (first.clause) {
                // A receiver prepended to the signature has no parameter of its own in the clause.
                const auto shift = first.params.size() - first.clause->params.size();
                if (offIndex >= shift && offIndex - shift < first.clause->params.size()) {
                    param = &first.clause->params[offIndex - shift];
                }
            }
            if (param && param->type) {
                labelLast(
                    "this has type " + actual, (*param->type)->location,
                    "expected because of this parameter");
            } else {
                labelLast("this has type " + actual, {}, "");
            }
        }
    } else {
        error(
            diag::Code::NoOverloadDifferentArguments, site.loc,
            {{"name", sourceName(site.name)}, {"signatures", signatures}});
    }
    // Lowered all the same only where the check does not gate the build (`--no-check`), and there
    // the value decides, as it does for a receiver of unknown type: when the receiver is one the
    // function takes and only an argument is off (a truthy block for `filter`). Where every
    // candidate is a record's function and the receiver no such record (`"a b".whiteSpaces`,
    // Parsing's Input's), no value reaches one: the call fails as an undefined function, where it
    // is written.
    const bool receiverTaken = std::any_of(
        site.arityMatches.begin(), site.arityMatches.end(), [&](const Signature* candidate) {
            return !candidate->params.empty() && !site.argTypes.empty() &&
                   argMatchesParam(site.argTypes.front(), candidate->params.front());
        });
    const bool recordsOnly = std::all_of(
        site.arityMatches.begin(), site.arityMatches.end(), [&](const Signature* candidate) {
            if (candidate->params.empty()) {
                return false;
            }
            const auto* owner = std::get_if<NamedType>(&resolve(candidate->params.front())->kind);
            return owner && m_recordFields.contains(owner->name);
        });
    if (site.isDotCall && site.callExpr && !m_decidedCalls.contains(site.callExpr)) {
        if (receiverTaken) {
            decideDispatch(site.callExpr, site.name);
        } else if (
            recordsOnly && !site.argTypes.empty() &&
            !isUndetermined(resolve(site.argTypes.front()))) {
            m_decidedCalls[site.callExpr] = {CallKind::Hidden, ""};
        }
    }
    // A refused call answers what its candidate declares when that is a type of its own; a letter
    // this call never bound (`F<[C]>` of a `traverse` whose step answered no container) would only
    // be reported again where the result is used. Nor one its candidates disagree on (Char's
    // `upperCase` answers a Char, String's a String): which one it is is not known.
    const auto declared = site.arityMatches[0]->result;
    const bool agreed =
        std::all_of(site.arityMatches.begin(), site.arityMatches.end(), [&](const auto* other) {
            return other->result && declared &&
                   typesEqual(resolve(other->result), resolve(declared));
        });
    return !agreed || (declared && containsOpenType(resolve(declared))) ? Type::unknown()
                                                                        : declared;
}

} // namespace kex::semantic
