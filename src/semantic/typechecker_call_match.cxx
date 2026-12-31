// Checking a call (TypeChecker::checkCallCore): which of those functions takes the arguments.
#include "../common/mangle.hxx"
#include "typechecker.hxx"
#include "typechecker_call.hxx"
#include "typechecker_internal.hxx"
#include "../common/named_arguments.hxx"
#include "../common/source_name.hxx"
#include "../common/well_known.hxx"
#include <algorithm>
#include <set>
#include <utility>

namespace kex::semantic {

using namespace kex::semantic::detail;

auto TypeChecker::placeNamedArguments(CallSite& site) -> std::optional<TypePtr> {
    // Named arguments occupy their declared slots, while positional arguments
    // (including the trailing block) fill the remaining slots in order. Keep
    // omitted optional slots unknown, rather than checking the written named
    // argument order against an unrelated parameter. This is especially
    // important for callback-first APIs with independent optional settings.
    // Only normalize a uniform layout: overloaded layouts need per-candidate
    // placement and must not be guessed from the first signature.
    //
    // A call through a receiver (`t.text(:id, doc: "...")`) has the receiver
    // as its first argument, which no parameter name covers, and its layout
    // is read from the overloads that receiver can take: named arguments
    // used to be checked in written order there, so skipping a defaulted
    // parameter checked the next one against it.
    if (!site.sigs->empty()) {
        const auto* functionCall =
            site.callExpr ? std::get_if<ast::FunctionCall>(&site.callExpr->kind) : nullptr;
        const auto* named = functionCall   ? &functionCall->namedArgs
                            : site.dotCall ? &site.dotCall->namedArgs
                                           : nullptr;
        const bool throughReceiver = site.isDotCall && !kex::mangle::hasScope(site.name);
        const std::size_t receiverSlots = throughReceiver ? 1 : 0;
        // A label no function of this name in reach declares, in `greet(…)` and `JSON.parse(…)`
        // alike: a call written with a dot went unchecked, and both backends failed on the label.
        // Left to the call where one of them does not say its parameters' names.
        if (named && !named->empty() &&
            std::none_of(site.sigs->begin(), site.sigs->end(), [](const Signature& sig) {
                return sig.paramNames.empty() && !sig.params.empty();
            })) {
            std::vector<std::string> labels;
            for (const auto& sig : *site.sigs) {
                labels.insert(labels.end(), sig.paramNames.begin(), sig.paramNames.end());
            }
            std::sort(labels.begin(), labels.end());
            // A slot called on its server takes `within:`, how long to wait, which no slot
            // declares.
            const auto receiver = throughReceiver && !site.argTypes.empty()
                                      ? resolve(site.argTypes.front())
                                      : nullptr;
            const auto* server = receiver ? std::get_if<NamedType>(&receiver->kind) : nullptr;
            const bool takesWithin =
                receiver &&
                ((server && server->name == kex::names::kServerType) || containsOpenType(receiver));
            for (const auto& [label, _] : *named) {
                if (std::binary_search(labels.begin(), labels.end(), label) ||
                    (takesWithin && label == "within")) {
                    continue;
                }
                if (const auto hint = closestName(label, labels); !hint.empty()) {
                    error(
                        diag::Code::UnknownNamedArgumentDidYouMean, site.loc,
                        {{"label", label}, {"name", site.name}, {"hint", hint}});
                } else {
                    error(
                        diag::Code::UnknownNamedArgument, site.loc,
                        {{"label", label}, {"name", site.name}});
                }
            }
        }
        std::vector<const Signature*> layouts;
        for (const auto& sig : *site.sigs) {
            if (sig.paramNames.empty() ||
                sig.paramNames.size() + receiverSlots != sig.params.size()) {
                continue;
            }
            // A receiver not yet known (a block's parameter) takes any.
            if (throughReceiver) {
                if (site.argTypes.empty()) {
                    continue;
                }
                const auto receiver = resolve(site.argTypes.front());
                if (!containsOpenType(receiver) &&
                    !argMatchesParam(receiver, resolve(sig.params.front()))) {
                    continue;
                }
            }
            layouts.push_back(&sig);
        }
        const bool uniform = !layouts.empty() &&
                             (throughReceiver || layouts.size() == site.sigs->size()) &&
                             std::all_of(layouts.begin(), layouts.end(), [&](const Signature* sig) {
                                 return sig->paramNames == layouts.front()->paramNames &&
                                        sig->params.size() == layouts.front()->params.size() &&
                                        sig->requiredParams == layouts.front()->requiredParams;
                             });
        if (named && !named->empty() && uniform) {
            const auto& layout = *layouts.front();
            const auto positionalCount =
                functionCall ? functionCall->args.size() : site.dotCall->args.size();
            const bool hasBlock =
                functionCall ? bool(functionCall->block) : bool(site.dotCall->block);
            std::vector<TypePtr> ordered(layout.params.size());
            // The argument expressions, placed as their types are, so what reads them by slot (a
            // Float parameter's integer literal, a defaulted Optional's plain value) reads the
            // right one.
            const bool exprsLaidOut = site.argExprs.size() == site.argTypes.size();
            std::vector<const ast::Expr*> orderedExprs(layout.params.size(), nullptr);
            const auto place = [&](std::size_t slot, std::size_t from) {
                ordered[slot] = site.argTypes[from];
                if (exprsLaidOut) {
                    orderedExprs[slot] = site.argExprs[from];
                }
            };
            bool valid =
                site.argTypes.size() == receiverSlots + positionalCount + named->size() + hasBlock;
            if (valid && throughReceiver) {
                place(0, 0);
            }
            for (size_t i = 0; valid && i < named->size(); ++i) {
                const auto it = std::find(
                    layout.paramNames.begin(), layout.paramNames.end(), (*named)[i].first);
                if (it == layout.paramNames.end()) {
                    valid = false;
                    break;
                }
                const auto slot = receiverSlots + std::distance(layout.paramNames.begin(), it);
                if (ordered[slot]) {
                    valid = false;
                    break;
                }
                place(slot, receiverSlots + positionalCount + i);
            }
            size_t next = receiverSlots;
            for (size_t i = 0; valid && i < positionalCount + hasBlock; ++i) {
                while (next < ordered.size() && ordered[next]) {
                    ++next;
                }
                if (next == ordered.size()) {
                    valid = false;
                    break;
                }
                place(next++, i < positionalCount ? receiverSlots + i : site.argTypes.size() - 1);
            }
            if (valid) {
                const auto required = layout.requiredParams.value_or(layout.params.size());
                for (size_t i = 0; i < ordered.size(); ++i) {
                    if (!ordered[i] && i < required) {
                        error(
                            diag::Code::MissingRequiredArgument, site.loc,
                            {{"param", layout.paramNames[i - receiverSlots]},
                             {"name", sourceName(site.name)}});
                        return Type::unknown();
                    }
                    if (!ordered[i]) {
                        ordered[i] = Type::unknown();
                    }
                }
                site.argTypes = std::move(ordered);
                if (exprsLaidOut) {
                    site.argExprs = std::move(orderedExprs);
                }
            }
        }
        wrapDefaultedOptionals(*site.sigs, site.argTypes, site.argExprs);
    }
    return std::nullopt;
}

auto TypeChecker::typeBeforeMatching(CallSite& site) -> std::optional<TypePtr> {
    // `let hello = makeGreeter("Hello")` is a top-level zero-arg binding (every top-level `let NAME
    // = EXPR` is a 0-param function — see Parser::parseFunctionDef), and referencing it as a bare
    // identifier auto-calls it (Evaluator::autoCallZeroArgConstant). `hello("Alice")` is the same
    // idiom through a call: auto-call `hello` to get the closure `makeGreeter` returned, then apply
    // "Alice" to *that* — not "call hello with 1 argument," which is what zero arity would
    // otherwise mean. Only a single, unambiguous 0-param signature triggers this (an overload set
    // with a 0-param AND non-0-param signature is a real arity question, not this idiom).
    if (site.sigs->size() == 1 && (*site.sigs)[0].params.empty() && !site.argTypes.empty()) {
        // The value the binding holds is what is called.
        if (site.callExpr) {
            m_decidedCalls[site.callExpr] = {CallKind::ValueCall, site.name};
        }
        const auto held = resolve((*site.sigs)[0].result);
        if (const auto* function = std::get_if<FuncType>(&held->kind)) {
            if (function->params.size() == site.argTypes.size()) {
                for (size_t i = 0; i < site.argTypes.size(); ++i) {
                    if (!argMatchesParam(site.argTypes[i], function->params[i])) {
                        typeMismatch(site.loc, function->params[i], site.argTypes[i]);
                    }
                }
                return function->result;
            }
            error(
                diag::Code::ReturnedFunctionArity, site.loc,
                {{"name", sourceName(site.name)},
                 {"expected", std::to_string(function->params.size())},
                 {"actual", std::to_string(site.argTypes.size())}});
            return function->result;
        }
        // What it returns is no function (`Time.now(22)`): there is nothing to apply the arguments
        // to. Undetermined, or a Block named as such, it may be one.
        const auto* named = std::get_if<NamedType>(&held->kind);
        if (!containsOpenType(held) && !(named && named->name == kex::names::kBlockType)) {
            error(
                diag::Code::TakesNoArguments, site.loc,
                {{"name", sourceName(site.name)},
                 {"actual", std::to_string(site.argTypes.size())}});

            return held;
        }
        return Type::unknown();
    }

    // `This` (the trait placeholder) has no substitution mechanism implemented yet, so
    // it can leak through as a literal NamedType("This") from a `param :
    // This` annotation inside a `make` block. A call involving it can't be
    // meaningfully checked against any signature here — reporting a
    // mismatch against the wrong (imported or unrelated) candidate would be
    // actively misleading, so bail out rather than guess.
    //
    // In a trait's default, though, `This` is the default's own type, `this`
    // has it, and a generic parameter takes it like any type: bailing out
    // there left `others.reduce(this) { ... }` undecided, which the checker
    // passed and the BEAM could not lower.
    for (const auto& argType : site.argTypes) {
        if (isThisPlaceholder(argType) && !site.answeredByRequirement && !m_currentTrait) {
            return Type::unknown();
        }
    }

    // Trait-bounded receiver: `item.describe()` where `item: Describable`. The trait function takes
    // priority over imported overloads of the same name.
    if (!site.argTypes.empty()) {
        auto receiver = resolve(site.argTypes[0]);
        if (auto* ct = std::get_if<ConstrainedType>(&receiver->kind)) {
            if (const TraitDef* trait = m_traits.get(ct->traitName)) {
                for (const auto& req : trait->requiredFunctions) {
                    if (req.name == site.name) {
                        return req.result;
                    }
                }
            }
        }
    }

    // Namespace call heuristic: `BuiltIn.foo(x)` or any call where the
    // receiver resolves to Unknown (an undefined namespace sentinel like
    // `BuiltIn`). The UFCS desugaring adds the receiver as argTypes[0], but
    // if the receiver is Unknown and no overload matches the full arity while
    // overloads DO match with the receiver dropped, treat it as a plain
    // function call through a namespace — drop argTypes[0] and re-check.
    //
    // Not for a known module's function called by its qualified name
    // (`Type.fieldValues(value, 0)`): its arguments carry no receiver, so the
    // first one is an argument, and dropping it because it is an `Any` let an
    // extra argument through to fail at run time.
    if (!site.argTypes.empty() && (isUndetermined(site.argTypes[0])) &&
        !kex::mangle::hasScope(site.name)) {
        bool anyFullMatch = false;
        bool anyDroppedMatch = false;
        for (const auto& sig : *site.sigs) {
            if (sig.params.size() == site.argTypes.size()) {
                bool matches = true;
                for (size_t i = 0; i < sig.params.size(); i++) {
                    if (!argumentFits(site, i, sig.params[i])) {
                        matches = false;
                        break;
                    }
                }
                anyFullMatch = anyFullMatch || matches;
            }
            if (sig.params.size() == site.argTypes.size() - 1) {
                bool matches = true;
                for (size_t i = 0; i < sig.params.size(); i++) {
                    if (!argumentFits(site, i + 1, sig.params[i])) {
                        matches = false;
                        break;
                    }
                }
                anyDroppedMatch = anyDroppedMatch || matches;
            }
        }
        if (!anyFullMatch && anyDroppedMatch) {
            return checkCall(site.name, {site.argTypes.begin() + 1, site.argTypes.end()}, site.loc);
        }
    }

    // Name collision guard: a make-block function isn't registered here at all (see
    // checkFunctionDef), so `this.modulo(...)` inside a user-defined `make CustomType do let
    // modulo(...) ... end` would otherwise get checked against an imported `modulo` signature
    // purely because the names match — a different, unrelated function. Applies to any receiver
    // type (NamedType or primitive) — if no overload's first param can accept the receiver, this is
    // a make-block dot call, not a known function call. For primitive receivers outside of make
    // blocks (m_currentMakeType is empty), imported interfaces are authoritative and a mismatch is
    // a real type error.
    if (site.isDotCall && !site.argTypes.empty() &&
        (std::holds_alternative<NamedType>(site.argTypes[0]->kind) ||
         (!site.hasUser && m_currentMakeType &&
          (std::holds_alternative<PrimitiveType>(site.argTypes[0]->kind) ||
           std::holds_alternative<SizedIntType>(site.argTypes[0]->kind))))) {
        bool anyFirstParamPlausible = false;
        bool anyConstrainedFirstParam = false;
        // A candidate carrying an Unknown parameter is one whose real contract the checker never
        // learned — the shape-only entries the source-derived interface path records for
        // un-annotated `make` functions, where the compiled artifacts would have given real types.
        // A function with any such candidate has a candidate list that cannot be treated as the
        // whole truth, so no mismatch is provable from it. TYPE VARIABLES are a different thing
        // entirely and stay provable: `[A]` is a known, genuinely generic contract.
        bool anyUnknownParamCandidate = false;
        for (const auto& sig : *site.sigs) {
            // A signature this call could not possibly reach says nothing about it. `write` is
            // FileHandle's at 2 parameters and a capability stand-in's at 3, and letting the
            // 3-parameter one count as an "unknown candidate" switched off the mismatch report for
            // the 2-argument call — writing through a read-only handle stopped being an error the
            // moment any such stand-in existed (kexhq/kex#143). Same range the overload match below
            // uses.
            const std::size_t requiredParams = sig.requiredParams.value_or(sig.params.size());
            if (site.argTypes.size() < requiredParams || site.argTypes.size() > sig.params.size()) {
                continue;
            }
            if (!sig.params.empty()) {
                if (std::holds_alternative<ConstrainedType>(sig.params[0]->kind)) {
                    anyConstrainedFirstParam = true;
                }
                // Only an unknown RECEIVER leaves the candidate's reach unknown. One whose receiver
                // is known and refuses this one is not the function called, whatever else it left
                // unannotated: Mock's `read : Mock.Files -> ? -> ...` made `layer.read(1)` on a
                // record check clean.
                if (mentionsUnknownParam(sig.params[0]) || argumentFits(site, 0, sig.params[0])) {
                    for (const auto& param : sig.params) {
                        if (mentionsUnknownParam(param)) {
                            anyUnknownParamCandidate = true;
                            break;
                        }
                    }
                }
                if (argumentFits(site, 0, sig.params[0])) {
                    anyFirstParamPlausible = true;
                    break;
                }
            }
        }
        if (site.isDotCall && anyConstrainedFirstParam && !anyFirstParamPlausible) {
            auto receiverKey = m_traits.implementorKey(site.argTypes[0]);
            if (!m_traits.hasConformances(receiverKey)) {
                anyConstrainedFirstParam = false;
            }
        }
        // A receiver no candidate accepts is usually the guard's case above —
        // but not when the receiver type is fully known and we are in
        // ordinary code. `Date.of(...).iso` (a `Date` function on a
        // `Result<Date, TimeError>`) landed here and was waved through, which
        // is why it only failed at runtime, as `if_clause` on BEAM. Fall
        // through to the mismatch report instead.
        //
        // Inside a make block the tables are incomplete on purpose (the type
        // under check has its own functions unregistered — see checkFunctionDef),
        // and a gradual receiver genuinely isn't known, so both stay permissive.
        // `date.day` is a field read, not a call to Integer's `day`. Local
        // record layouts are known by name; an IMPORTED record's are not —
        // `recordArities` counts fields without naming them — so any field
        // access on one has to stay permissive until interfaces carry field
        // names (they exist in KexI metadata; display registration uses them).
        const bool receiverIsField = [&] {
            auto* named = std::get_if<NamedType>(&site.argTypes[0]->kind);
            if (!named) {
                return false;
            }
            if (auto record = findRecordFields(*named); record != m_recordFields.end()) {
                return record->second.count(site.name) > 0;
            }
            return m_importedInterfaces &&
                   m_importedInterfaces->recordArities.count(named->name) > 0;
        }();
        // The receiver's own shape is what decides this, not its type arguments: `Ok(b)` is
        // `Result<Box, ?>`, and the unknown error side says nothing about whether some `label`
        // accepts a Result. A receiver that is ITSELF unknown or a type variable stays permissive,
        // and the enclosing condition already restricts this to those shapes. A function a trait
        // gives the receiver's type — required or defaulted — is legitimate even though no
        // signature names that type: an inherited default is registered under whichever type
        // overrode it, if any (`shout : Player -> String` while `Bot` inherits it).
        const bool traitProvides = traitFunctionInReach(site.argTypes[0], site.name);
        if (!anyFirstParamPlausible && traitProvides) {
            if (const auto [trait, required] =
                    m_traits.requiredFunction(site.argTypes[0], site.name);
                required &&
                missesRequiredArity(*required, site.argTypes.size(), site.name, site.loc)) {
                return required->result;
            }
        }
        // Inside a `make` block, its own type calling one of its own functions is as provable as
        // outside it: every function of the block is registered before any body is checked
        // (`this.countdown()` for `countdown(k)`).
        const bool ownBlockCall = [&] {
            if (!m_inMakeBlock || !ownFunctionOfMake(site.name)) {
                return false;
            }
            const auto* receiver = std::get_if<NamedType>(&resolve(site.argTypes[0])->kind);
            const auto* own = std::get_if<NamedType>(&resolve(m_currentMakeType)->kind);
            return receiver && own && ownTypeIdentity(receiver->name) == ownTypeIdentity(own->name);
        }();
        // So is a slot of the receiver's serving, registered before any body too: `this.add()` in
        // `make Server<Tally>` for `slot add(by)` passed the check, and failed at run time
        // (kexhq/kex#1091).
        const bool slotCall = servingSlotWaits(site.argTypes[0], site.name).has_value();
        // The leniency inside a `make` block is for its own type only, the one whose tables may
        // still be filling: a receiver of another type is as known there as outside.
        // `self.watch(worker, ~ended, 7)` in a slot, `self` a `Server<Guard>` inside `make Guard`,
        // checked clean and failed to lower (kexhq/kex#1158).
        const bool ownTypeReceiver = [&] {
            // A module's function, called through its path (`Math.sqrt(this, 0)` in `make
            // Integer`), is none of the block's own.
            if (!m_inMakeBlock || !m_currentMakeType || kex::mangle::hasScope(site.name)) {
                return false;
            }
            const auto receiverType = resolve(site.argTypes[0]);
            const auto ownType = resolve(m_currentMakeType);
            const auto* receiver = std::get_if<NamedType>(&receiverType->kind);
            const auto* own = std::get_if<NamedType>(&ownType->kind);
            if (receiver && own) {
                return ownTypeIdentity(receiver->name) == ownTypeIdentity(own->name);
            }
            // A Bool or an Integer is the block's own type only in `make Bool` or `make Integer`:
            // `IO.printLine(true, 0)` in `make Probe` checked clean, then printed `true0` on the
            // walker and was an undefined function on BEAM (found by `make fuzz-metamorphic`).
            if (!receiver && isFullyConcrete(ownType)) {
                return typesEqual(receiverType, ownType);
            }
            return true;
        }();
        const bool provableMismatch = (!ownTypeReceiver || ownBlockCall || slotCall) &&
                                      isFullyConcrete(headShapeOf(site.argTypes[0])) &&
                                      !receiverIsField && !traitProvides &&
                                      !anyUnknownParamCandidate;
        // A receiver only an out-of-scope `make` takes (`d.number` on a `Day` whose `make` is
        // `Cal`'s, without `using Cal`) has no visible function, whatever same-named functions
        // other types have.
        if (!anyFirstParamPlausible && site.callExpr) {
            if (auto hidden = hiddenMakeTaking(site.name, site.argTypes); !hidden.empty()) {
                m_decidedCalls[site.callExpr] = {CallKind::Hidden, hidden};
                return Type::unknown();
            }
        }
        // A default the type inherits answers the call: the type's own.
        if (!anyFirstParamPlausible && traitProvides && site.callExpr) {
            if (const auto own = ownTypeAnswers(site.argTypes, site.name)) {
                if (missesTraitArity(site.argTypes, site.name, site.loc)) {
                    return Type::unknown();
                }
                m_decidedCalls[site.callExpr] = own->decision();
                return Type::unknown();
            }
        }
        // Not when the type's own function rejects this refinement: writing through a read-only
        // FileHandle is a mismatch, whatever Writable says.
        if (!anyFirstParamPlausible && traitProvides && !site.hasReceiverRefinementConflict) {
            if (auto answered = claimedTraitAnswers(site.argTypes, site.name, site.callExpr)) {
                return answered;
            }
        }
        // A trait default stands in for a function the receiver's type has no signature for. Where
        // the type does have typed functions of this name, only at other arities (Measure's
        // `to(String)` and its overloads, with Showable's default beside them), the call has the
        // wrong number of arguments: `1500.gram.to()` checked clean, and BEAM found no clause for
        // it.
        const bool typedAtOtherArity =
            traitProvides &&
            std::any_of(site.sigs->begin(), site.sigs->end(), [&](const Signature& sig) {
                if (sig.params.empty()) {
                    return false;
                }
                const auto first = resolve(sig.params.front());
                return !std::holds_alternative<TypeVar>(first->kind) &&
                       !mentionsUnknownParam(first) && argumentFits(site, 0, sig.params.front());
            });
        if (!site.authoritative && !anyFirstParamPlausible && !typedAtOtherArity &&
            !anyConstrainedFirstParam && !site.hasReceiverRefinementConflict && !provableMismatch) {
            // A default the receiver's type inherits, with no home module to answer for it
            // (`(0..4).map`, Enumerable's on Range): the value picks the body at run time.
            if (site.callExpr && traitProvides) {
                decideDispatch(site.callExpr, site.name);
            }
            return Type::unknown();
        }
    }
    return std::nullopt;
}

auto TypeChecker::matchCandidates(CallSite& site) -> void {
    for (const auto& sig : *site.sigs) {
        const auto* functionCall =
            site.callExpr ? std::get_if<ast::FunctionCall>(&site.callExpr->kind) : nullptr;
        const auto* named = functionCall   ? &functionCall->namedArgs
                            : site.dotCall ? &site.dotCall->namedArgs
                                           : nullptr;
        // A candidate whose parameter names cannot take these labels is no candidate: `m.to(String,
        // in: 5)` is not `to(value, t, radix:)`. Through a receiver the names may or may not list
        // the receiver, which no label can name.
        const bool throughReceiver = site.isDotCall && !kex::mangle::hasScope(site.name);
        auto names = sig.paramNames;
        if (throughReceiver && !names.empty() && names.size() == sig.params.size()) {
            names.erase(names.begin());
        }
        const std::size_t receiverSlots = throughReceiver ? 1 : 0;
        if (named && !named->empty() && !names.empty() &&
            names.size() + receiverSlots == sig.params.size()) {
            std::vector<std::string> labels;
            for (const auto& [label, _] : *named) {
                labels.push_back(label);
            }
            const bool labelsKnown =
                std::all_of(labels.begin(), labels.end(), [&](const std::string& label) {
                    return std::any_of(
                        site.sigs->begin(), site.sigs->end(), [&](const Signature& candidate) {
                            return std::find(
                                       candidate.paramNames.begin(), candidate.paramNames.end(),
                                       label) != candidate.paramNames.end();
                        });
                });
            const auto required = sig.requiredParams.value_or(sig.params.size());
            std::vector<bool> defaulted(names.size(), false);
            for (std::size_t i = required > receiverSlots ? required - receiverSlots : 0;
                 i < defaulted.size(); ++i) {
                defaulted[i] = true;
            }
            const auto positional = functionCall
                                        ? functionCall->args.size() + bool(functionCall->block)
                                        : site.dotCall->args.size() + bool(site.dotCall->block);
            if (labelsKnown && !namedArgumentsFit(names, defaulted, labels, positional)) {
                continue;
            }
        }

        // A trailing parameter with a default may be omitted, so the accepted range is
        // [requiredParams, params.size()] rather than one number.
        const std::size_t required = sig.requiredParams.value_or(sig.params.size());
        if (site.argTypes.size() < required || site.argTypes.size() > sig.params.size()) {
            continue;
        }
        site.arityMatches.push_back(&sig);

        // Only the arguments actually PASSED are checked: an omitted defaulted parameter has no
        // argument to compare against.
        bool allMatch = true;
        for (size_t i = 0; i < site.argTypes.size(); i++) {
            if (!argumentFits(site, i, sig.params[i])) {
                allMatch = false;
                break;
            }
        }
        if (allMatch && !genericConflictAt(site, sig)) {
            site.fullMatches.push_back(&sig);
        }
    }
}

auto TypeChecker::narrowMatches(CallSite& site) -> void {
    // A trait receiver is a fallback for concrete implementations of the
    // same function.  Once a concrete receiver signature matches, do not let a
    // universal trait implementation win merely because another parameter in
    // its signature is more precise.  In particular, Measure.to(String) must
    // keep precedence over Showable.to(String).
    if (site.isDotCall && site.fullMatches.size() > 1 && !site.argTypes.empty()) {
        const auto firstKind = [&](const Signature* signature) {
            return signature->params.empty() ? ParameterKind::Open
                                             : parameterKind(signature->params.front());
        };
        const bool hasConcreteReceiverMatch = std::any_of(
            site.fullMatches.begin(), site.fullMatches.end(), [&](const Signature* signature) {
                return !signature->params.empty() &&
                       firstKind(signature) == ParameterKind::Concrete;
            });
        // A higher-kinded trait's requirement (`map` on any `F<A>`, §8.2) is such a universal one
        // too: `[1].map` is the list's own.
        if (hasConcreteReceiverMatch) {
            std::erase_if(site.fullMatches, [&](const Signature* signature) {
                return firstKind(signature) == ParameterKind::Bound;
            });
        }
    }

    // A lambda passed for a function parameter says how many parameters it takes. Between overloads
    // that differ there (`f: Integer -> Bool`, `f: (Integer, Integer) -> Bool`), the one taking as
    // many as the lambda names is meant: a `{ |x, y| ... }` also fits the one-parameter overload as
    // a destructuring block, and was given it, both backends then running the wrong function
    // (kexhq/kex#1594). A destructuring block still fits where no overload takes its count.
    if (site.fullMatches.size() > 1 && site.argExprs.size() == site.argTypes.size()) {
        const ast::Expr* trailing = nullptr;
        if (site.dotCall && site.dotCall->block) {
            trailing = site.dotCall->block->get();
        } else if (const auto* call = site.callExpr
                                          ? std::get_if<ast::FunctionCall>(&site.callExpr->kind)
                                          : nullptr;
                   call && call->block) {
            trailing = call->block->get();
        }
        std::vector<std::pair<std::size_t, std::size_t>> lambdas;
        for (std::size_t i = 0; i < site.argExprs.size(); ++i) {
            const auto* written = site.argExprs[i]                ? site.argExprs[i]
                                  : i + 1 == site.argExprs.size() ? trailing
                                                                  : nullptr;
            if (const auto* lambda = written ? std::get_if<ast::Lambda>(&written->kind) : nullptr) {
                lambdas.emplace_back(i, lambda->params.size());
            }
        }
        // How many parameters a function parameter takes, as a block written for it names them:
        // `(A, B) -> C` two, as blockParameterTypes spreads it.
        const auto takes = [&](const TypePtr& param) -> std::optional<std::size_t> {
            const auto* function = std::get_if<FuncType>(&resolve(param)->kind);
            if (!function) {
                return std::nullopt;
            }
            if (function->params.size() == 1) {
                if (const auto* tuple = std::get_if<TupleType>(&resolve(function->params[0])->kind);
                    tuple && tuple->elements.size() > 1) {
                    return tuple->elements.size();
                }
            }
            return function->params.size();
        };
        if (!lambdas.empty()) {
            std::vector<const Signature*> counted;
            for (const auto* signature : site.fullMatches) {
                if (std::all_of(lambdas.begin(), lambdas.end(), [&](const auto& lambda) {
                        return lambda.first < signature->params.size() &&
                               takes(signature->params[lambda.first]) == lambda.second;
                    })) {
                    counted.push_back(signature);
                }
            }
            if (!counted.empty() && counted.size() < site.fullMatches.size()) {
                site.fullMatches = std::move(counted);
            }
        }
    }
}

auto TypeChecker::chooseMatch(CallSite& site) -> std::optional<TypePtr> {
    // 5c: Pick the most-specific full match when there are several. Specificity per param: concrete
    // named/list/func type (2) > trait-constrained (1) > TypeVar/Unknown (0). A signature A
    // dominates B if A >= B at every position and > at least one. Concrete ties between explicitly
    // overlapping union/constrained signatures are ambiguous. Unknown/generic clause sets retain
    // deterministic fallback, and identical signatures remain ordinary multi-clause functions.
    if (site.fullMatches.size() > 1) {
        auto paramSpec = [&](const TypePtr& p) { return static_cast<int>(parameterKind(p)); };
        auto dominates = [&](const Signature* a, const Signature* b) {
            bool aWins = false;
            // The positions passed: a defaulted parameter leaves one side longer.
            for (size_t i = 0;
                 i < site.argTypes.size() && i < a->params.size() && i < b->params.size(); i++) {
                int sa = paramSpec(a->params[i]);
                int sb = paramSpec(b->params[i]);
                if (sb > sa) {
                    return false;
                }
                if (sa > sb) {
                    aWins = true;
                }
            }
            return aWins;
        };
        std::vector<const Signature*> undominated;
        for (const auto* cand : site.fullMatches) {
            bool dominated = false;
            for (const auto* other : site.fullMatches) {
                if (other == cand) {
                    continue;
                }
                if (dominates(other, cand)) {
                    dominated = true;
                    break;
                }
            }
            if (!dominated) {
                undominated.push_back(cand);
            }
        }
        // Overloads that take blocks of different shapes (`times` with the index or without) both
        // accept a block of no parameters: the block as written says which one it is for.
        {
            const auto* functionCall =
                site.callExpr ? std::get_if<ast::FunctionCall>(&site.callExpr->kind) : nullptr;
            const auto* blockExpr = functionCall && functionCall->block ? functionCall->block->get()
                                    : site.dotCall && site.dotCall->block
                                        ? site.dotCall->block->get()
                                        : nullptr;
            if (const auto* written =
                    blockExpr ? std::get_if<ast::Lambda>(&blockExpr->kind) : nullptr) {
                const auto takesIt = [&](const Signature* candidate) {
                    if (candidate->params.empty()) {
                        return false;
                    }
                    const auto* block =
                        std::get_if<FuncType>(&resolve(candidate->params.back())->kind);
                    return block && block->params.size() == written->params.size();
                };
                if (std::any_of(undominated.begin(), undominated.end(), takesIt)) {
                    std::erase_if(undominated, [&](const Signature* candidate) {
                        return !takesIt(candidate);
                    });
                }
            }
        }
        // Matching a candidate can bind an argument's type variable: a tagged literal's `re` result
        // became `Regex` while the Regex overload of `replace` was tried, after the prelude's
        // `replace(String, String, String)` had already matched it unbound. Choosing among the
        // stale matches then sent `text.replace(re`y`, …)` to the String function and BEAM died
        // with badarg (kexhq/kex#560). Keep only the candidates the arguments still match, as they
        // now resolve. Every candidate already passed the arity check above, a defaulted trailing
        // parameter left out included, so only the arguments actually passed are compared, as
        // there.
        {
            std::vector<const Signature*> stillMatching;
            for (const auto* candidate : undominated) {
                bool matches = true;
                for (size_t i = 0; matches && i < site.argTypes.size(); ++i) {
                    matches =
                        argMatchesParam(resolve(site.argTypes[i]), resolve(candidate->params[i]));
                }
                if (matches) {
                    stillMatching.push_back(candidate);
                }
            }
            if (!stillMatching.empty() && stillMatching.size() < undominated.size()) {
                undominated = std::move(stillMatching);
            }
        }
        std::vector<const Signature*> distinct;
        for (const auto* candidate : undominated) {
            bool duplicate =
                std::any_of(distinct.begin(), distinct.end(), [&](const Signature* other) {
                    return sameParameters(*other, *candidate);
                });
            if (!duplicate) {
                distinct.push_back(candidate);
            }
        }
        const Signature* best =
            undominated.empty() ? site.fullMatches.front() : undominated.front();
        // A dot call dispatches on its RECEIVER, so a candidate whose first parameter is exactly
        // the receiver's type is the one written for it. Equally specific candidates otherwise fall
        // back to declaration order, which picked `factor : SIUnit -> _` for a `Measure` receiver
        // as soon as the receiver stopped being inferred as Unknown.
        if (site.isDotCall && !site.argTypes.empty()) {
            const auto receiver = resolve(site.argTypes.front());
            for (const auto* candidate : undominated) {
                if (!candidate->params.empty() &&
                    typesEqual(resolve(candidate->params.front()), receiver)) {
                    best = candidate;
                    break;
                }
            }
        }
        const bool concreteArguments =
            std::all_of(site.argTypes.begin(), site.argTypes.end(), [&](const TypePtr& argument) {
                auto resolved = resolve(argument);
                return !std::holds_alternative<TypeVar>(resolved->kind) &&
                       !std::holds_alternative<UnknownType>(resolved->kind);
            });
        bool typedCandidates = false;
        for (size_t left = 0; left < distinct.size() && !typedCandidates; ++left) {
            for (size_t right = left + 1; right < distinct.size() && !typedCandidates; ++right) {
                // The parameters both have: a defaulted one (`string(prefix = "#")` beside URI's
                // `string`) gives one more, and reading past the other's end crashed the checker
                // (found by `make fuzz-lsp`).
                const auto shared =
                    std::min(distinct[left]->params.size(), distinct[right]->params.size());
                for (size_t i = 0; i < shared; ++i) {
                    const auto& a = distinct[left]->params[i];
                    const auto& b = distinct[right]->params[i];
                    if (typesEqual(a, b)) {
                        continue;
                    }
                    const bool explicitOverlap =
                        (std::holds_alternative<UnionType>(a->kind) &&
                         std::holds_alternative<UnionType>(b->kind)) ||
                        (std::holds_alternative<ConstrainedType>(a->kind) &&
                         std::holds_alternative<ConstrainedType>(b->kind));
                    if (explicitOverlap) {
                        typedCandidates = true;
                        break;
                    }
                }
            }
        }
        if (distinct.size() > 1 && concreteArguments && typedCandidates) {
            std::string signatures;
            for (const auto* candidate : distinct) {
                signatures += "\n\n" + displaySignature(site.name, *candidate);
            }
            error(
                diag::Code::AmbiguousOverload, site.loc,
                {{"name", sourceName(site.name)}, {"signatures", signatures}});
        }
        // An unconstrained shorthand receiver (for example `&.kilo`) can match several concrete
        // receiver overloads. Picking the first one would permanently specialize the closure to
        // declaration order; keep its intermediate result permissive until the surrounding function
        // chain or a call site supplies a concrete receiver.
        if (distinct.size() > 1 && !concreteArguments) {
            if (site.callExpr) {
                decideDispatch(site.callExpr, site.name);
            }
            // A parameter of the function being checked, written without a type and passed where
            // the overloads part ways, takes what they take between them: `let show(x) =
            // describe(x)` with `describe` on Integer and on String makes `x` an `Integer |
            // String`, so `show(2.5)` is refused where it is written rather than reaching no clause
            // at run time (kexhq/kex#643).
            if (!site.isDotCall) {
                for (size_t i = 0; i < site.argTypes.size(); ++i) {
                    if (const auto* var = std::get_if<TypeVar>(&resolve(site.argTypes[i])->kind);
                        var && isInferenceVariable(*var) && var->id >= m_clauseVarMark) {
                        if (auto taken = overloadsTake(distinct, i)) {
                            unifyVar(var->id, taken);
                        }
                    }
                }
            }
            // One result whichever runs is that result.
            const auto result = resolve(distinct.front()->result);
            if (isConcreteValue(result) &&
                std::all_of(distinct.begin(), distinct.end(), [&](const Signature* candidate) {
                    return typesEqual(resolve(candidate->result), result);
                })) {
                return result;
            }
            return Type::unknown();
        }
        if (best) {
            // Rebuild fullMatches with best first so the code below uses it
            std::vector<const Signature*> reordered = {best};
            for (const auto* s : site.fullMatches) {
                if (s != best) {
                    reordered.push_back(s);
                }
            }
            site.fullMatches = std::move(reordered);
        }
    }

    // When every full match is vacuous (params all Unknown/TypeVar, or only trait bounds — e.g. a
    // trait default function with no type annotation) but concrete-typed arity matches exist that
    // DIDN'T match while agreeing on the receiver, prefer the concrete sigs for error reporting so
    // real type mismatches aren't masked by the generic overload.
    if (!site.fullMatches.empty()) {
        auto isVacuous = [&](const Signature* sig) {
            return std::none_of(sig->params.begin(), sig->params.end(), [&](const TypePtr& p) {
                return parameterKind(p) == ParameterKind::Concrete;
            });
        };
        bool allVacuous = true;
        for (const auto* fm : site.fullMatches) {
            if (!isVacuous(fm)) {
                allVacuous = false;
                break;
            }
        }
        // A receiver written as a type (`make Number do let to(...)`, read from source with its
        // shape only) is more than a candidate that takes ANY receiver says: such a candidate is
        // not the receiver's own, and its concrete parameters must not clear the full match. The
        // prelude's `Number.to(String, format)` lost to the generic `to(A, Type<B>, Integer)` this
        // way wherever interfaces come from source (the browser REPL), so `x.to(String,
        // Number.format...)` was refused and `using Complex` never checked.
        const auto anyReceiver = [&](const Signature* sig) {
            return !sig->params.empty() &&
                   parameterKind(sig->params.front()) == ParameterKind::Open;
        };
        const bool fullMatchNamesReceiver =
            site.isDotCall &&
            std::any_of(
                site.fullMatches.begin(), site.fullMatches.end(),
                [&](const Signature* sig) { return !sig->params.empty() && !anyReceiver(sig); });
        if (allVacuous) {
            bool hasConcrete = false;
            for (const auto* am : site.arityMatches) {
                if (isVacuous(am) ||
                    std::find(site.fullMatches.begin(), site.fullMatches.end(), am) !=
                        site.fullMatches.end()) {
                    continue;
                }
                if (fullMatchNamesReceiver && anyReceiver(am)) {
                    continue;
                }
                // Only a concrete sig that accepts the FIRST argument speaks
                // for this call. For a receiver call that argument is the
                // receiver, and a concrete sig for some other receiver type
                // must not mask a legitimately matching generic default (a
                // user type's trait default function, say).
                //
                // The same holds for a plain call, where the rule used to be
                // skipped: the prelude's receiver functions are all callable
                // bare through UFCS, so `merge : {A: B} -> {A: B} -> {A: B}`
                // was a "concrete candidate" for a user's own
                // `merge : Number -> Number -> Number`, cleared its full match
                // and reported `merge(4, 2)` as expecting a Map. Any prelude
                // function name a program reused as a free function with
                // trait-bounded parameters was unusable (kexhq/kex#208).
                if (!am->params.empty() && !site.argTypes.empty() &&
                    !argumentFits(site, 0, am->params[0])) {
                    continue;
                }
                hasConcrete = true;
                break;
            }
            if (hasConcrete) {
                site.fullMatches.clear();
            }
        }
    }

    // With no evidence about the receiver, prefer an overload whose receiver is itself generic.
    // That one is written to accept anything; an overload naming a concrete receiver is a
    // specialization for a type this call has no reason to believe in. Without the preference the
    // winner was whichever sorted first, so `let show(x) = x.to(String)` answered `String` — the
    // result of units.kex's `to(measure: Measure, String)` — where the general `to(value, String)`
    // in conversion.kex says `String?`.
    if (site.isDotCall && site.fullMatches.size() > 1 && !site.argTypes.empty()) {
        const auto receiver = resolve(site.argTypes[0]);
        if (std::holds_alternative<TypeVar>(receiver->kind) ||
            std::holds_alternative<UnknownType>(receiver->kind)) {
            // A trait-bounded receiver (`Showable`) outranks a bare variable: it accepts anything
            // that satisfies the bound AND says more about the result. `x.to(String)` picks `to :
            // Showable -> String?` over the untyped `to(value, t)`, whose result is only
            // `unknown?`.
            const auto rank = [&](const Signature* candidate) {
                if (candidate->params.empty()) {
                    return 2;
                }
                switch (parameterKind(candidate->params[0])) {
                    case ParameterKind::Bound: return 0;
                    case ParameterKind::Open: return 1;
                    case ParameterKind::Concrete: return 2;
                }
                return 2;
            };
            std::stable_sort(
                site.fullMatches.begin(), site.fullMatches.end(),
                [&](const Signature* left, const Signature* right) {
                    return rank(left) < rank(right);
                });
            // Two candidates for DIFFERENT concrete receiver types (a local `Cursor.advance` beside
            // the prelude's `Parsing.Input.advance`), and nothing says which this value is: no
            // choice here is a decision. Picking the first bound the receiver to it — a false
            // "returns Parsing.Input" error, and an import lowering then called on a Cursor. The
            // value decides.
            std::set<std::string> receiverHeads;
            for (const auto* candidate : site.fullMatches) {
                if (rank(candidate) == 2) {
                    receiverHeads.insert(typeToString(headShapeOf(resolve(candidate->params[0]))));
                }
            }
            if (receiverHeads.size() > 1) {
                if (site.callExpr) {
                    decideDispatch(site.callExpr, site.name);
                }
                return Type::unknown();
            }
        }
    }
    return std::nullopt;
}

auto TypeChecker::genericConflictAt(CallSite& site, const Signature& sig)
    -> std::optional<std::pair<std::size_t, TypePtr>> {
    return genericConflict(sig, site.argTypes, [&](std::size_t i, const TypePtr& param) {
        return selectedTypeArgument(site, i, param);
    });
}

} // namespace kex::semantic
