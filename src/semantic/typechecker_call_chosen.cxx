// Checking a call (TypeChecker::checkCallCore): what the chosen function makes of the call.
#include "../common/mangle.hxx"
#include "resolve_core.hxx"
#include "typechecker.hxx"
#include "typechecker_call.hxx"
#include "typechecker_internal.hxx"
#include "../common/source_name.hxx"
#include "../common/well_known.hxx"
#include <algorithm>
#include <functional>
#include <set>
#include <utility>

namespace kex::semantic {

using namespace kex::semantic::detail;

auto TypeChecker::retakeOnFirstValue(CallSite& site) -> std::optional<TypePtr> {
    if (!site.dotCall && site.callExpr && site.sigs == &site.merged) {
        const auto selected = static_cast<size_t>(site.fullMatches[0] - site.merged.data());
        if (selected >= site.localSigCount &&
            selected - site.localSigCount < site.importedFunctions.size()) {
            m_calledModules[site.callExpr] =
                site.importedFunctions[selected - site.localSigCount]->sourceModule;
        }
    }
    // `f(x, a)` is `x.f(a)` written another way (kexhq/kex#1588), after its module is recorded
    // above, which the LSP documents it by. A function an import declares in a `make` block or a
    // trait is reached through its first argument, and only the form `x.f(a)` records which one:
    // lowered by its name, `to(clock, String)` went to the generic `to` where `clock.to(String)`
    // went to Showable's, and printed the record's fields on BEAM instead of its own `showValue`.
    // Checked as that form, the two are one call.
    if (!site.dotCall && site.callExpr && site.sigs == &site.merged &&
        !kex::mangle::hasScope(site.name)) {
        const auto* call = std::get_if<ast::FunctionCall>(&site.callExpr->kind);
        const auto selected = static_cast<size_t>(site.fullMatches[0] - site.merged.data());
        const bool throughFirstArgument =
            selected >= site.localSigCount &&
            selected - site.localSigCount < site.importedFunctions.size() &&
            site.importedFunctions[selected - site.localSigCount]->isReceiverFunction;
        // Not where one of the program's own functions takes the call as well: written `f(x)`, it
        // is the one that runs (spec/local_function_default_beside_prelude.kex), which the ranking
        // of #1588 is to make the rule for both forms.
        const auto userCandidates = site.localSigCount + site.importedFunctions.size();
        const bool ownAlsoMatches = std::any_of(
            site.fullMatches.begin(), site.fullMatches.end(), [&](const Signature* sig) {
                return static_cast<size_t>(sig - site.merged.data()) >= userCandidates;
            });
        if (call && throughFirstArgument && !ownAlsoMatches && call->namedArgs.empty() &&
            !call->args.empty()) {
            std::vector<const ast::Expr*> values;
            for (const auto& arg : call->args) {
                values.push_back(arg.get());
            }
            if (call->block) {
                values.push_back(call->block->get());
            }
            if (values.size() == site.argTypes.size()) {
                const auto result =
                    decideCallOnFirstValue(*site.callExpr, site.name, values, site.argTypes);
                // The call as written is the one an editor asks about: what was selected for the
                // form it was checked as.
                if (const auto decided = m_letterReceiverCalls.find(site.callExpr);
                    decided != m_letterReceiverCalls.end()) {
                    if (const auto selection = m_selectedCallSignatures.find(decided->second);
                        selection != m_selectedCallSignatures.end()) {
                        m_selectedCallSignatures[site.callExpr] = selection->second;
                    }
                }

                return result;
            }
        }
    }
    return std::nullopt;
}

auto TypeChecker::recordDotTarget(CallSite& site, const Signature& matched)
    -> std::optional<TypePtr> {
    if (site.dotCall) {
        bool isReceiver = !kex::mangle::hasScope(site.name);
        const ImportedFunction* resolved = nullptr;
        // `merged` is importedSigs ++ local make functions ++ user functions, so the winner's index
        // says where it came from. When it came from a LOCAL make-block function, the call must not
        // be bound to an imported target — doing so is how `b.get(0)` on a user record with its own
        // `get` was lowered to `kex_prelude:get/2` and died at runtime, purely because the prelude
        // also has a `get`.
        bool winnerIsLocal = false;
        bool winnerIsMakeFunction = false;
        if (site.sigs == &site.merged) {
            auto selected = static_cast<size_t>(site.fullMatches[0] - site.merged.data());
            if (selected < site.localSigCount) {
                winnerIsLocal = true;
                winnerIsMakeFunction = true;
            } else if (
                selected >= site.localSigCount &&
                selected - site.localSigCount < site.importedFunctions.size()) {
                resolved = site.importedFunctions[selected - site.localSigCount];
            } else {
                winnerIsLocal = true;
            }
        }
        if (!resolved && !winnerIsLocal) {
            int matchedArity = static_cast<int>(matched.params.size());
            for (const auto* candidate : site.importedFunctions) {
                if (candidate->backendArity == matchedArity) {
                    resolved = candidate;
                    break;
                }
            }
        }
        // Pinning a receiver call to one provider is only sound when the
        // receiver's type is actually known. It often is not — a binding
        // from a constructor pattern (`Just(d) ->`) carries no payload
        // type yet — and then every same-arity signature "matches", so the
        // winner is whichever came first. `d.get(:year, "?")` on a Map
        // bound to `Kex.Regex:get/3` (Match's accessor) and died with
        // function_clause on BEAM, while the walker dispatched on the
        // runtime value and read the map (examples/regexes.kex).
        //
        // Leaving the call unpinned costs nothing: it lowers to the same
        // runtime-dispatching path the walker takes.
        const bool receiverUnknown = [&] {
            if (!isReceiver || site.argTypes.empty()) {
                return false;
            }
            const auto receiver = resolve(site.argTypes[0]);
            return isUndetermined(receiver);
        }();
        if (resolved && receiverUnknown) {
            for (const auto* candidate : site.importedFunctions) {
                if (candidate == resolved || candidate->backendArity != resolved->backendArity ||
                    candidate->backendModule == resolved->backendModule) {
                    continue;
                }
                resolved = nullptr;
                site.ambiguousReceiver = true;
                break;
            }
        }
        // Same for a LOCAL make-block function: a module flattened into this unit owns the name for
        // its own receiver type, and an unknown receiver is no evidence that this call means that
        // type. Pinning it sent every `get` in a program that says `using Regex` to Match's
        // accessor.
        if (!resolved && winnerIsMakeFunction && receiverUnknown) {
            for (const auto* candidate : site.importedFunctions) {
                if (candidate->backendArity == static_cast<int>(matched.params.size())) {
                    winnerIsMakeFunction = false;
                    site.ambiguousReceiver = true;
                    break;
                }
            }
        }
        // Overloads that DISAGREE about what the receiver is are no evidence about it either, even
        // when they share a backend module — the checks above only notice ambiguity across modules.
        // Without this, `x.to(String)` on an unconstrained `x` bound it to Measure because
        // units.kex's `to` happened to sort first, and `let show(x) = x.to(String)` inferred as
        // `Measure -> String`, rejecting `show(42)`. `x.route` on an unconstrained `x` is as much a
        // read of some record's `route` FIELD as a call of this function, when a record in view
        // declares one. Taking the function typed the receiver as the function's owner: a closure's
        // `context.route` became a call on an unrelated record the moment that record gained a
        // `route` function (kexhq/kex#476). Neither is evidence; leave both open.
        if (receiverUnknown && isReceiver && site.argTypes.size() == 1 && !matched.params.empty()) {
            const auto owner = typeToString(resolve(matched.params.front()));
            const auto ownerBase = owner.substr(0, owner.find('<'));
            auto inView = [&](const std::string& record) {
                if (m_programRecords.count(record)) {
                    return true;
                }
                auto imports = [&](const std::vector<ImportSelection>& list) {
                    return std::any_of(
                        list.begin(), list.end(), [&](const ImportSelection& import) {
                            return record.rfind(import.module + ".", 0) == 0;
                        });
                };
                if (imports(m_declarationImports)) {
                    return true;
                }
                return std::any_of(m_importScopeStack.begin(), m_importScopeStack.end(), imports);
            };
            for (const auto& [record, fields] : m_recordFields) {
                if (record != ownerBase && fields.count(site.name) && inView(record)) {
                    return Type::unknown();
                }
            }
        }
        if (!site.ambiguousReceiver && receiverUnknown && site.fullMatches.size() > 1) {
            std::string receiverType;
            for (const auto* candidate : site.fullMatches) {
                if (candidate->params.empty()) {
                    continue;
                }
                auto current = typeToString(resolve(candidate->params[0]));
                if (receiverType.empty()) {
                    receiverType = std::move(current);
                } else if (receiverType != current) {
                    site.ambiguousReceiver = true;
                    break;
                }
            }
        }
        if (resolved) {
            // The export's own flag is the whole answer: the module that owns it carries no effect
            // of its own (kexhq/kex#130).
            bool resolvedFoul = resolved->signature.isFoul;
            ResolvedCallTarget target{
                resolved->sourceModule,
                resolved->backendModule,
                resolved->backendFunction,
                resolved->backendArity,
                isReceiver,
                resolvedFoul,
                false,
                resolved->paramNames,
            };
            target.defaultSources = resolved->defaultSources;
            // A free function lists the parameter its receiver is passed as; the target names only
            // those after it.
            if (isReceiver && !target.paramNames.empty() &&
                target.paramNames.size() == matched.params.size()) {
                target.paramNames.erase(target.paramNames.begin());
                if (!target.defaultSources.empty()) {
                    target.defaultSources.erase(target.defaultSources.begin());
                }
            }
            // A slot of another unit's serving type, called on its running server: lowered as a
            // slot of this unit's is.
            if (resolved->remoteSlot) {
                for (const auto& param : matched.params) {
                    target.localDispatchTypes.push_back(typeToString(resolve(param)));
                }
                target.servingSlot = true;
                // A private slot of another unit's serving: only its own module sends it.
                if (resolved->privateSlot && !withinModule(resolved->sourceModule)) {
                    const auto* server =
                        matched.params.empty()
                            ? nullptr
                            : std::get_if<NamedType>(&resolve(matched.params.front())->kind);
                    const auto* state =
                        server && server->typeArgs.size() == 1
                            ? std::get_if<NamedType>(&resolve(server->typeArgs.front())->kind)
                            : nullptr;
                    error(
                        diag::Code::PrivateSlot, site.dotCall->receiver->location,
                        {{"name", site.name},
                         {"type", state ? state->name : resolved->sourceModule}});
                }
                target.isServingCast = typesEqual(resolve(matched.result), Type::voidType());
                target.servingRefusable = refusableSlotResult(matched.result);
                // As for a slot of this unit's: a cast has no reply to wait for, and lowering would
                // drop the timeout.
                if (target.isServingCast) {
                    for (const auto& [label, value] : site.dotCall->namedArgs) {
                        if (label == "within") {
                            error(
                                diag::Code::WithinOnCastSlot,
                                value ? value->location : site.dotCall->receiver->location);
                        }
                    }
                }
            }
            for (std::size_t i = 0; i < matched.params.size(); ++i) {
                const auto resolvedParam = resolve(matched.params[i]);
                const auto addRequiredDictionary = [&](const std::string& traitName) {
                    const bool backendExpectsDictionary =
                        resolved->backendArity >
                        static_cast<int>(matched.params.size() + target.traitDictionaries.size());
                    if (!backendExpectsDictionary) {
                        return;
                    }
                    const auto* trait = m_traits.get(traitName);
                    const bool functionIsRequired =
                        trait &&
                        std::any_of(
                            trait->requiredFunctions.begin(), trait->requiredFunctions.end(),
                            [&](const auto& required) { return required.name == site.name; });
                    const bool callsTraitImplementationDirectly =
                        i == 0 && isReceiver && functionIsRequired &&
                        resolved->backendFunction == site.name + "/" + traitName;
                    if (trait && !trait->requiredFunctions.empty() &&
                        !callsTraitImplementationDirectly) {
                        target.traitDictionaries.push_back({i, traitName});
                    }
                };
                if (const auto* constrained = std::get_if<ConstrainedType>(&resolvedParam->kind)) {
                    addRequiredDictionary(constrained->traitName);
                } else if (const auto* named = std::get_if<NamedType>(&resolvedParam->kind)) {
                    addRequiredDictionary(named->name);
                }
            }
            if (isReceiver && !matched.params.empty() && !site.argTypes.empty() &&
                m_importedInterfaces) {
                // The CALL-SITE receiver (`argTypes[0]`), not the winner's: matching the winner
                // against itself covers tautologically, which miscompiled `None.blank?` to
                // `blank?/Bool` and `None.to` to `to/Atom`.
                auto head = resolve_core::staticReceiverHead(
                    *resolved, resolve(site.argTypes[0]), *m_importedInterfaces,
                    [this](const TypePtr& type) { return expandTypeAliases(type); });
                if (head) {
                    target.staticReceiverHead = std::move(*head);
                }
            }
            // Who owns the call (ownerOfCall): lowering used to decide this again by reading the
            // receiver's type back.
            const bool competing = std::any_of(
                site.importedFunctions.begin(), site.importedFunctions.end(),
                [&](const ImportedFunction* candidate) {
                    return candidate->backendModule != target.backendModule &&
                           candidate->backendArity == target.backendArity;
                });
            const auto owner =
                ownerOfCall(site.argTypes, site.name, target.backendModule, competing);
            switch (owner.owner) {
                case CallOwner::Winner: {
                    // A receiver whose type is erased (an `Any`) is no type to pick a per-type
                    // implementation for (`showValue/Showable`, the trait default): its module's
                    // dispatcher decides by the value, as the walker does.
                    const auto erased =
                        !site.argTypes.empty() && isUndetermined(resolve(site.argTypes[0]));
                    if (erased && target.backendFunction.starts_with(site.name + "/")) {
                        const auto dispatcher = std::find_if(
                            site.importedFunctions.begin(), site.importedFunctions.end(),
                            // The call's own arity, not the winner's: a trait implementation
                            // (`to/Showable`) takes its dictionary too, and `reason.to(String)` on
                            // an `Any` went to Optional's `to/3` (`to(Result) { ... }`), which
                            // BEAM's IR verification refused.
                            [&](const ImportedFunction* candidate) {
                                return candidate->backendModule == target.backendModule &&
                                       candidate->backendFunction == site.name &&
                                       candidate->backendArity ==
                                           static_cast<int>(matched.params.size());
                            });
                        if (dispatcher != site.importedFunctions.end()) {
                            m_resolvedCalls[site.dotCall] = dispatcherTarget(**dispatcher);
                            break;
                        }
                    }
                    m_resolvedCalls[site.dotCall] = std::move(target);
                    break;
                }
                case CallOwner::ReceiverType:
                    // The receiver's own type answers; lowering reaches it.
                    if (site.callExpr) {
                        m_decidedCalls[site.callExpr] = owner.own.decision();
                    }
                    // A type of a unit compiled apart: the dispatcher of the one module declaring
                    // the function for it (`connection.close`, Net.Socket's).
                    if (!owner.own.home.empty() && owner.own.moduleFunction.empty()) {
                        std::set<std::string> modules;
                        const ImportedFunction* dispatcher = nullptr;
                        for (const auto* candidate : site.importedFunctions) {
                            if (candidate->backendArity != target.backendArity ||
                                candidate->signature.params.empty()) {
                                continue;
                            }
                            const auto* receiver = std::get_if<NamedType>(
                                &resolve(candidate->signature.params.front())->kind);
                            if (!receiver || ownTypeIdentity(receiver->name) != owner.own.type) {
                                continue;
                            }
                            modules.insert(candidate->backendModule);
                            if (candidate->backendFunction == site.name) {
                                dispatcher = candidate;
                            }
                        }
                        if (modules.size() == 1 && dispatcher) {
                            m_resolvedCalls[site.dotCall] = dispatcherTarget(*dispatcher);
                        } else if (modules.empty()) {
                            // A trait default it inherits (`set.any?`, Enumerable's): its home
                            // module forwards that to where its unit emitted it, under the
                            // function's own name.
                            auto inherited = target;
                            inherited.backendModule = owner.own.home;
                            inherited.backendFunction = site.name;
                            inherited.staticReceiverHead.clear();
                            inherited.localDispatchTypes.clear();
                            m_resolvedCalls[site.dotCall] = std::move(inherited);
                        }
                    }
                    break;
                case CallOwner::Value:
                    if (site.callExpr) {
                        decideDispatch(site.callExpr, site.name);
                    }
                    break;
            }
        } else if (winnerIsMakeFunction) {
            // `private do ... end` inside a `make` block means "only callable within that make"
            // (docs/modules.md). Enforced here because visibility is erased by both backends: a
            // private function is an ordinary one to them, so nothing stopped another module from
            // calling one (rodolfo docs/kex-issues.md #13, kexhq/kex#281).
            if (!matched.params.empty()) {
                if (auto* owner = std::get_if<NamedType>(&resolve(matched.params.front())->kind);
                    owner) {
                    // A slot of `X` sent to its `Server<X>`: private ones only from `X`'s own code,
                    // whichever unit declares `X`.
                    if (owner->name == kex::names::kServerType && owner->typeArgs.size() == 1) {
                        checkPrivateSlot(site.name, owner->typeArgs.front(), site.dotCall);
                    }
                    auto hidden = m_privateMakeFunctions.find(owner->name + "#" + site.name);
                    // A top-level `make` belongs to no module, and every caller is "within" the
                    // empty one: `User { ... }.secret` from `main` passed (kexhq/kex#780). There,
                    // only a `make` block of the same type may call it.
                    const auto* inMake =
                        m_inMakeBlock && m_currentMakeType
                            ? std::get_if<NamedType>(&resolve(m_currentMakeType)->kind)
                            : nullptr;
                    // Each module that declares it privately may call its own (kexhq/kex#1444).
                    const auto permittedIn = [&](const std::string& module) {
                        return module.empty() ? inMake && inMake->name == owner->name
                                              : withinModule(module);
                    };
                    // The one this call runs may be another module's, which hides nothing: `push`
                    // of two `make`s for one type.
                    if (hidden != m_privateMakeFunctions.end() &&
                        hidden->second.contains(matched.makeModule) &&
                        std::none_of(hidden->second.begin(), hidden->second.end(), permittedIn)) {
                        const auto& module = *hidden->second.rbegin();
                        error(
                            module.empty() ? diag::Code::PrivateMakeFunction
                                           : diag::Code::PrivateMakeFunctionInModule,
                            site.dotCall->receiver->location,
                            {{"name", site.name}, {"type", owner->name}, {"module", module}});
                    }
                }
            }
            ResolvedCallTarget target;
            target.backendFunction = site.name;
            target.backendArity = static_cast<int>(matched.params.size());
            target.passesReceiver = true;
            target.isFoul = matched.isFoul;
            // Lowering places named arguments by these. A make-function reached from another
            // compilation unit used to arrive with none, and `router.start(port: 4000)` failed to
            // lower.
            target.paramNames = matched.paramNames;
            if (!matched.params.empty()) {
                auto receiver = resolve(matched.params.front());
                auto* named = std::get_if<NamedType>(&receiver->kind);
                target.isServingCast = named && named->name == kex::names::kServerType &&
                                       m_slotFunctionNames.count(site.name) &&
                                       typesEqual(resolve(matched.result), Type::voidType());
                target.servingRefusable = named && named->name == kex::names::kServerType &&
                                          m_slotFunctionNames.count(site.name) &&
                                          refusableSlotResult(matched.result);
                // A slot is a message to the running server, never a function of a state value; and
                // through `self` a slot whose sender waits would wait on this very server.
                if (const auto waits = servingSlotWaits(receiver, site.name)) {
                    const bool onServer = named && named->name == kex::names::kServerType;
                    target.servingSlot = onServer;
                    const auto* selfReceiver =
                        site.dotCall->receiver
                            ? std::get_if<ast::Identifier>(&site.dotCall->receiver->kind)
                            : nullptr;
                    if (!onServer) {
                        error(
                            diag::Code::SlotCalledOnState, site.loc,
                            {{"name", site.name}, {"type", typeToString(receiver)}});
                    } else if (
                        *waits && !m_currentSlot.empty() && selfReceiver &&
                        selfReceiver->name == "self") {
                        error(diag::Code::SelfBlockingSlot, site.loc, {{"name", site.name}});
                    }
                }
            }
            if (target.isServingCast) {
                for (const auto& [label, value] : site.dotCall->namedArgs) {
                    if (label == "within") {
                        error(
                            diag::Code::WithinOnCastSlot,
                            value ? value->location : site.dotCall->receiver->location);
                    }
                }
            }
            for (const auto& param : matched.params) {
                target.localDispatchTypes.push_back(typeToString(resolve(param)));
            }
            if (!matched.typeValueOwner.empty() && !target.localDispatchTypes.empty()) {
                target.localDispatchTypes.front() = matched.typeValueOwner;
            }
            m_resolvedCalls[site.dotCall] = std::move(target);
        }
    }
    return std::nullopt;
}

auto TypeChecker::bindArguments(CallSite& site, const Signature& matched) -> void {
    // Propagate the param types back to any TypeVar arguments so that unannotated params are
    // constrained by the functions they're passed into (e.g. `let f(s) = s.split(",")` constrains
    // `s` to String). Only apply when the param is concrete — skip generic params that themselves
    // contain TypeVars (e.g. `first : [A] -> A?`).
    const auto typeContainsVar = [](const TypePtr& t) {
        return anyType(
            t, [](const TypePtr& node) { return std::holds_alternative<TypeVar>(node->kind); });
    };
    for (size_t i = 0; i < site.argTypes.size() && i < matched.params.size(); i++) {
        // The receiver of an ambiguous call is exactly the argument this match says nothing about:
        // binding it to the winner's param type would then TYPE it as that overload's receiver (a
        // Map inferred as Regex's `Match`), which is worse than leaving it unknown.
        if (i == 0 && site.ambiguousReceiver) {
            continue;
        }
        auto resolved = resolve(site.argTypes[i]);
        if (auto* tv = std::get_if<TypeVar>(&resolved->kind)) {
            const auto& param = matched.params[i];
            // Negative ids are per-signature generic placeholders, not inference variables, and
            // every signature numbers its own from -1. Binding one in the global substitution made
            // an unrelated signature's `A` mean whatever the last such call passed: after
            // `args.at(i).or("")` (String), `(0..3).filter` returned [String] and its block param
            // typed as String.
            if (deferIfPending(resolved, param, site.loc)) {
                continue;
            }
            if (isInferenceVariable(*tv) && !typeContainsVar(param)) {
                // A receiver typed by nothing but the function's name is a guess (`item.name` makes
                // `item` a Weekday).
                if (i == 0) {
                    m_guessedReceiverTypes.insert(typeToString(param));
                }
                unifyVar(tv->id, param);
            }
        } else if (!unify(resolved, matched.params[i], /*bindRight=*/false)) {
            // Accepted by a §4.5 rule rather than as the same type (a promotion, a union member):
            // bind what still lines up.
            fixNestedVariables(resolved, matched.params[i]);
        }
    }
}

auto TypeChecker::bindLetters(CallSite& site, const Signature& matched)
    -> std::unordered_map<int, TypePtr> {
    // Instantiate interface-level generic placeholders in the result from the actual arguments. For
    // example, `Result<X, E>.or : X -> X` called on `Result<Regex, RegexError>` must return Regex;
    // leaking the table placeholder made a following overloaded call silently select a same-arity
    // target for any type.
    std::unordered_map<int, TypePtr> genericSubst;
    // A letter met again in a later argument has the holes the first one left filled by it:
    // `wrapBy(None, 1)` is an `Integer?`, and `inc(Error("x"), 1)` a `Result<Integer, String>`
    // (kexhq/kex#1165). Only a fully known type fills them, and a known answer stands:
    // `optionalByte.or(0)` stays a Byte, the literal is no reason to widen it, and a block's own
    // result does not settle the type it is checked against. A written `Any` is known too, not a
    // hole: `json["name"].or("?")` on a `Map<String, Any>` stays an Any, as the map may hold
    // anything there.
    const auto hasHole = [&](const TypePtr& type) {
        return anyType(
            resolvedThroughout(type),
            [](const TypePtr& part) {
                const auto* unknown = std::get_if<UnknownType>(&part->kind);
                return std::holds_alternative<TypeVar>(part->kind) ||
                       (unknown && !unknown->written);
            },
            NullType::Unknown);
    };
    bool insideFunction = false;
    const auto bindLetter = [&](int id, const TypePtr& actual) {
        auto type = resolve(actual);
        auto [entry, inserted] = genericSubst.try_emplace(id, type);
        // An Integer and a Float for one letter make it a Float, as `1 + 2.5` is (§23.6): `add(1,
        // 2.5)` on `add(T is Number => a: T, b: T) -> T` was typed Integer and returned 3.5. Only
        // toward the Float: a Byte meeting an Integer literal stays a Byte.
        const auto floating = [](const TypePtr& t) {
            return std::holds_alternative<SizedFloatType>(t->kind);
        };
        if (!inserted && isNumericType(entry->second) && isNumericType(type) && floating(type) &&
            !floating(entry->second)) {
            entry->second = std::move(type);
            return;
        }
        // A later argument that is a union the first one is a member of: `merge([1], [2, "a"])` for
        // `merge(xs: [X], ys: [X]) -> [X]` is an `[Integer | String]`, as it is the other way
        // round.
        if (!inserted && !insideFunction && std::holds_alternative<UnionType>(type->kind) &&
            !hasHole(entry->second) && !hasHole(type) && argMatchesParam(entry->second, type)) {
            entry->second = std::move(type);
            return;
        }
        if (!inserted && hasHole(entry->second) && !containsUnsolved(resolvedThroughout(type)) &&
            typesEqual(resolve(joinBranchType(entry->second, type)), type)) {
            entry->second = std::move(type);
        }
    };
    std::function<void(const TypePtr&, const TypePtr&)> bindGenerics = [&](const TypePtr& pattern,
                                                                           const TypePtr& given) {
        if (!pattern || !given) {
            return;
        }
        if (auto* tv = std::get_if<TypeVar>(&pattern->kind); tv && isGenericLetter(*tv)) {
            bindLetter(tv->id, given);
            return;
        }
        if (auto* constrained = std::get_if<ConstrainedType>(&pattern->kind);
            constrained && constrained->genericId < 0) {
            bindLetter(constrained->genericId, given);
            return;
        }
        const auto actual = mergedApplications(given);
        // `F<A>` against `Box<Integer>` binds F to the constructor `Box` and A to Integer (§8.2),
        // whatever form the actual takes.
        if (auto* pa = std::get_if<TypeApp>(&pattern->kind)) {
            auto applied = applicationOf(resolve(actual));
            if (applied) {
                applied = reshapedApplication(std::move(*applied), pa->args.size());
            }
            if (!applied || applied->args.size() != pa->args.size()) {
                return;
            }
            bindGenerics(pa->head, applied->head);
            for (size_t i = 0; i < pa->args.size(); i++) {
                bindGenerics(pa->args[i], applied->args[i]);
            }
            return;
        }
        if (auto* pn = std::get_if<NamedType>(&pattern->kind)) {
            auto* an = std::get_if<NamedType>(&actual->kind);
            if (!an || pn->name != an->name || pn->typeArgs.size() != an->typeArgs.size()) {
                return;
            }
            for (size_t i = 0; i < pn->typeArgs.size(); i++) {
                bindGenerics(pn->typeArgs[i], an->typeArgs[i]);
            }
        } else if (auto* pl = std::get_if<ListType>(&pattern->kind)) {
            if (auto* al = std::get_if<ListType>(&actual->kind)) {
                bindGenerics(pl->element, al->element);
            }
        } else if (auto* pm = std::get_if<MapType>(&pattern->kind)) {
            if (auto* am = std::get_if<MapType>(&actual->kind)) {
                bindGenerics(pm->key, am->key);
                bindGenerics(pm->value, am->value);
            }
        } else if (auto* po = std::get_if<OptionalType>(&pattern->kind)) {
            if (auto* ao = std::get_if<OptionalType>(&actual->kind)) {
                bindGenerics(po->inner, ao->inner);
            }
        } else if (auto* pt = std::get_if<TupleType>(&pattern->kind)) {
            auto* at = std::get_if<TupleType>(&actual->kind);
            if (!at || pt->elements.size() != at->elements.size()) {
                return;
            }
            for (size_t i = 0; i < pt->elements.size(); i++) {
                bindGenerics(pt->elements[i], at->elements[i]);
            }
        } else if (auto* pf = std::get_if<FuncType>(&pattern->kind)) {
            auto* af = std::get_if<FuncType>(&actual->kind);
            if (!af || pf->params.size() != af->params.size()) {
                return;
            }
            const bool outer = std::exchange(insideFunction, true);
            for (size_t i = 0; i < pf->params.size(); i++) {
                bindGenerics(pf->params[i], af->params[i]);
            }
            bindGenerics(pf->result, af->result);
            insideFunction = outer;
        } else if (auto* pi = std::get_if<IntersectionType>(&pattern->kind)) {
            // Each constraint applies to the same actual value. This is what binds R in `R & {
            // name: String }` to the full nominal argument rather than to its visible row alone.
            for (const auto& member : pi->members) {
                bindGenerics(member, actual);
            }
        } else if (auto* pr = std::get_if<RecordType>(&pattern->kind)) {
            if (auto* ar = std::get_if<RecordType>(&actual->kind)) {
                for (const auto& [name, fieldPattern] : pr->fields) {
                    auto found =
                        std::find_if(ar->fields.begin(), ar->fields.end(), [&](const auto& field) {
                            return field.first == name;
                        });
                    if (found != ar->fields.end()) {
                        bindGenerics(fieldPattern, found->second);
                    }
                }
            } else if (auto* named = std::get_if<NamedType>(&actual->kind)) {
                auto record = findRecordFields(*named);
                if (record != m_recordFields.end()) {
                    for (const auto& [name, fieldPattern] : pr->fields) {
                        auto found = record->second.find(name);
                        if (found != record->second.end()) {
                            bindGenerics(fieldPattern, found->second);
                        }
                    }
                }
            }
        }
    };
    for (size_t i = 0; i < site.argTypes.size() && i < matched.params.size(); i++) {
        const auto selected = selectedTypeArgument(site, i, matched.params[i]);
        bindGenerics(matched.params[i], selected ? selected : resolve(site.argTypes[i]));
    }
    return genericSubst;
}

auto TypeChecker::applyLetters(
    CallSite& site,
    const Signature& matched,
    std::unordered_map<int, TypePtr>& genericSubst,
    const TypePtr& type) -> TypePtr {

    // Does a parameter mention the bound generic with this id?
    const auto genericInParams = [&](int id) {
        bool seen = false;
        std::function<void(const TypePtr&)> look = [&](const TypePtr& type) {
            if (seen || !type) {
                return;
            }
            if (const auto* bound = std::get_if<ConstrainedType>(&type->kind);
                bound && bound->genericId == id) {
                seen = true;
                return;
            }
            forEachTypeChild(type, look);
        };
        for (const auto& param : matched.params) {
            look(param);
        }
        return seen;
    };
    if (!type) {
        return type;
    }
    if (auto* var = std::get_if<TypeVar>(&type->kind)) {
        if (isInferenceVariable(*var)) {
            return type;
        }
        // One this call's arguments do not bind is this call's own unknown, fixed by how the result
        // is used: left the signature's placeholder, it matched anything wherever it went (`let one
        // = Process.self` used as two message types, `none() -> [A]` passed as [Integer] and
        // [String]).
        auto [found, fresh] = genericSubst.try_emplace(var->id, nullptr);
        if (fresh) {
            found->second = freshTypeVar();
        }
        return found->second;
    }
    // A bound generic (`N: Number`) is bound by its id as well.
    if (auto* constrained = std::get_if<ConstrainedType>(&type->kind);
        constrained && constrained->genericId < 0) {
        if (auto found = genericSubst.find(constrained->genericId); found != genericSubst.end()) {
            return found->second;
        }
        // One no parameter mentions (`pure(M is Monad => a: Integer) -> M<Integer>`) is this call's
        // own, fixed by how its result is used (`let xs: [Integer] = pure(1)`); still unknown once
        // the program is checked, it is reported there.
        if (!genericInParams(constrained->genericId)) {
            auto fresh = freshTypeVar();
            genericSubst.emplace(constrained->genericId, fresh);
            m_pendingLetters.push_back(
                {fresh, constrained->varName, constrained->traitName, sourceName(site.name),
                 site.loc});
            return fresh;
        }
        return type;
    }
    // A trait function's `This` is its receiver's type: `"x".repeat(3)` (Monoid's default) is a
    // String, and so is `repeat("x", 3)`.
    if (isThisPlaceholder(type) && !kex::mangle::hasScope(site.name) && !site.argTypes.empty()) {
        auto receiver = resolve(site.argTypes.front());
        if (!std::holds_alternative<UnknownType>(receiver->kind) &&
            !std::holds_alternative<TypeVar>(receiver->kind)) {
            // A number's `This` joins every number in a `This` slot.
            if (isNumericType(receiver)) {
                for (std::size_t i = 1; i < site.argTypes.size() && i < matched.params.size();
                     ++i) {
                    const auto arg = resolve(site.argTypes[i]);
                    if (isThisPlaceholder(resolve(matched.params[i])) && isNumericType(arg) &&
                        !typesEqual(arg, receiver)) {
                        receiver = unionOf(receiver, arg);
                    }
                }
            }
            return receiver;
        }
    }
    // Every nested type, function types included: a function-typed parameter is where a BLOCK is
    // passed, and skipping it left its variables the only ones standing — `nums.map { |x| x * 2 }`
    // reported the selected overload as `[Integer] -> (A -> B) -> [Integer]`, substituting the
    // receiver and result but not the block it was actually given.
    return mapTypeChildren(type, [&](const TypePtr& child) {
        return applyLetters(site, matched, genericSubst, child);
    });
}

auto TypeChecker::checkChosen(
    CallSite& site, const Signature& matched, std::unordered_map<int, TypePtr>& genericSubst)
    -> void {
    const auto applyGenerics = [&](const TypePtr& type) {
        return applyLetters(site, matched, genericSubst, type);
    };
    // What a function known by its interface was passed for each letter it needs (§12 step 7): its
    // bound placeholder, as this call bound it.
    if (site.callExpr && !matched.clause && !matched.typeParameters.empty()) {
        std::vector<std::pair<std::string, TypePtr>> passed;
        for (const auto& letter : matched.typeParameters) {
            TypePtr bound;
            std::function<void(const TypePtr&)> find = [&](const TypePtr& type) {
                if (bound || !type) {
                    return;
                }
                if (const auto* placeholder = std::get_if<ConstrainedType>(&type->kind);
                    placeholder && placeholder->varName == letter) {
                    bound = applyGenerics(type);
                    return;
                }
                forEachTypeChild(type, find);
            };
            for (const auto& param : matched.params) {
                find(param);
            }
            passed.emplace_back(letter, bound);
        }
        m_importedTypeBindings[site.callExpr] = std::move(passed);
    }
    // A function value passed for a generic function parameter must take what this call passes it:
    // `["a"].map(~inc)` was caught, but a value (`let f = ~inc; ["a"].map(f)`, or `~add(1)`) was
    // matched against `A -> B` while `A` was still open, and the call ran `inc("a")` (the plan's
    // §11, item 3). Against the parameter as this call made it (`String -> B`), each of the value's
    // parameters must accept what is passed; a result still open says nothing yet.
    for (std::size_t i = 0; i < site.argTypes.size() && i < matched.params.size(); ++i) {
        const auto param = resolve(matched.params[i]);
        const auto actual = resolvedThroughout(site.argTypes[i]);
        if (!std::holds_alternative<FuncType>(param->kind) || !containsTypeVariable(param) ||
            !std::holds_alternative<FuncType>(actual->kind)) {
            continue;
        }
        const auto instantiated = resolvedThroughout(applyGenerics(param));
        // What it returns, too, once the other arguments fixed it: the block of `xs.reduce(0) {
        // |acc, x| "no" }` must give the Integer its seed made `A`, and was let through as one.
        if (const auto mismatch = blockResultMismatch(instantiated, actual)) {
            const ast::Expr* argument = i < site.argExprs.size() ? site.argExprs[i] : nullptr;
            error(
                diag::Code::BlockResultMismatch, argument ? argument->location : site.loc,
                {{"name", sourceName(site.name)},
                 {"expected", typeToString(withWrittenLetters(mismatch->first))},
                 {"actual", typeToString(withWrittenLetters(mismatch->second))}});
            continue;
        }
        const auto* want = std::get_if<FuncType>(&instantiated->kind);
        const auto& got = std::get<FuncType>(actual->kind);
        if (!want || want->params.size() != got.params.size()) {
            continue;
        }
        for (std::size_t k = 0; k < want->params.size(); ++k) {
            const auto passed = resolvedThroughout(want->params[k]);
            const auto taken = resolvedThroughout(got.params[k]);
            if (containsUnsolved(passed) || containsUnsolved(taken) ||
                argMatchesParam(passed, taken)) {
                continue;
            }
            const ast::Expr* argument = i < site.argExprs.size() ? site.argExprs[i] : nullptr;
            error(
                diag::Code::NoOverloadArgumentMismatch, argument ? argument->location : site.loc,
                {{"name", site.name},
                 {"index", std::to_string(i + 1)},
                 {"expected", typeToString(instantiated)},
                 {"actual", typeToString(actual)},
                 {"signatures", ""}});
            break;
        }
    }
    // `sort`, `min` and `max` compare the elements with each other: a list mixing types `compare`
    // cannot order (`[half, 1, 0.25]`, a Rational beside plain numbers) has no order, though each
    // member is Comparable on its own. The walker and BEAM each sorted it some other way
    // (kexhq/kex#1412).
    if (!site.argTypes.empty() && !matched.params.empty()) {
        if (const auto unordered = unorderedElements(matched, site.argTypes.front())) {
            error(
                diag::Code::UnorderedElements, site.loc,
                {{"name", site.name},
                 {"receiver", typeToString(resolve(site.argTypes.front()))},
                 {"left", typeToString(unordered->first)},
                 {"right", typeToString(unordered->second)}});
        }
    }
    // A function of a bounded `make` applies where its bounds hold (#651): `(0.0..1.0).sum` is not,
    // since a Float is not Discrete.
    if (!site.argTypes.empty() && !matched.params.empty()) {
        if (const auto unmet = unmetReceiverBound(matched, site.argTypes.front())) {
            error(
                diag::Code::ReceiverBoundUnmet, site.loc,
                {{"name", site.name},
                 {"receiver", typeToString(resolve(site.argTypes.front()))},
                 {"argument", typeToString(unmet->first)},
                 {"trait", unmet->second}});
        }
    }
    for (std::size_t i = 0; i < site.argExprs.size() && i < matched.params.size(); ++i) {
        if (site.argExprs[i]) {
            auto taken = applyGenerics(resolve(matched.params[i]));
            // A plain value a defaulted `T?` parameter takes is a `T`.
            if (const auto* optional = std::get_if<OptionalType>(&taken->kind);
                optional && m_justArguments.contains(site.argExprs[i])) {
                taken = resolve(optional->inner);
            }
            // The selected overload's parameter is final.
            settleLiterals(*site.argExprs[i], taken);
            // `rgbaPixels(BEAM.wxImage.getData(image), alpha)`.
            adoptForeignResult(site.argExprs[i], applyGenerics(resolve(matched.params[i])));
        }
    }
    // A capture passed where a foul function is expected (a route's `Handler`) may name a foul one,
    // even from pure code (#640). Positional arguments line up with the parameters; a named one
    // goes to the parameter of its name.
    {
        const std::vector<std::pair<std::string, ast::ExprPtr>>* namedArgs = nullptr;
        if (site.dotCall) {
            namedArgs = &site.dotCall->namedArgs;
        } else if (site.callExpr) {
            if (const auto* function = std::get_if<ast::FunctionCall>(&site.callExpr->kind)) {
                namedArgs = &function->namedArgs;
            }
        }
        const auto isNamed = [&](const ast::Expr* expression) {
            return namedArgs &&
                   std::any_of(namedArgs->begin(), namedArgs->end(), [&](const auto& entry) {
                       return entry.second.get() == expression;
                   });
        };
        for (std::size_t i = 0; i < site.argExprs.size() && i < matched.params.size(); ++i) {
            // A trailing block has no expression among the arguments.
            const auto* call = site.dotCall ? nullptr
                               : site.callExpr
                                   ? std::get_if<ast::FunctionCall>(&site.callExpr->kind)
                                   : nullptr;
            const auto* trailing = site.dotCall && site.dotCall->block ? site.dotCall->block->get()
                                   : call && call->block               ? call->block->get()
                                                                       : nullptr;
            if (!site.argExprs[i] && trailing) {
                refuseDiscardedTries(*trailing, resolve(matched.params[i]));
            }
            if (!isNamed(site.argExprs[i])) {
                // Instantiated: a generic parameter (`A -> Bool`) is what this call made it
                // (`Integer -> Bool`).
                noteCaptureFlow(
                    site.argExprs[i], applyGenerics(resolve(matched.params[i])),
                    resolve(matched.params[i]));
            }
        }
        if (namedArgs) {
            for (const auto& [label, arg] : *namedArgs) {
                if (const auto at =
                        std::find(matched.paramNames.begin(), matched.paramNames.end(), label);
                    at != matched.paramNames.end()) {
                    // A receiver prepended to `params` has no name (Signature).
                    const auto index = static_cast<std::size_t>(at - matched.paramNames.begin()) +
                                       (matched.params.size() - matched.paramNames.size());
                    if (index < matched.params.size()) {
                        noteCaptureFlow(
                            arg.get(), applyGenerics(resolve(matched.params[index])),
                            resolve(matched.params[index]));
                    }
                }
            }
        }
    }
}

auto TypeChecker::recordChosen(
    CallSite& site,
    const Signature& matched,
    std::unordered_map<int, TypePtr>& genericSubst,
    const TypePtr& selectedResult) -> void {
    const auto applyGenerics = [&](const TypePtr& type) {
        return applyLetters(site, matched, genericSubst, type);
    };
    if (matched.clause) {
        const std::vector<std::pair<std::string, ast::ExprPtr>>* named = nullptr;
        if (site.dotCall) {
            named = &site.dotCall->namedArgs;
        } else if (
            const auto* function =
                site.callExpr ? std::get_if<ast::FunctionCall>(&site.callExpr->kind) : nullptr) {
            named = &function->namedArgs;
        }
        // A named argument does not stand at its parameter's place.
        if (!named || named->empty()) {
            m_patternCalls.push_back({site.callExpr, matched, site.name, site.argTypes, site.loc});
        }
    }
    if (site.callExpr) {
        Signature selected = matched;
        selected.name = site.name;
        if (site.dotCall) {
            if (auto target = m_resolvedCalls.find(site.dotCall); target != m_resolvedCalls.end()) {
                selected.isFoul = selected.isFoul || target->second.isFoul;
            }
        }
        for (auto& param : selected.params) {
            param = applyGenerics(resolve(param));
        }
        selected.result = selectedResult;
        // A distinct type's value runs as its backing value, so where a `Showable` parameter takes
        // one, its own `showValue` shows it.
        for (std::size_t i = 0; i < site.argTypes.size() && i < matched.params.size(); ++i) {
            const auto param = resolve(matched.params[i]);
            const auto* paramName = std::get_if<NamedType>(&param->kind);
            const auto* paramBound = std::get_if<ConstrainedType>(&param->kind);
            if (!(paramName && paramName->name == names::kShowableTrait) &&
                !(paramBound && paramBound->traitName == names::kShowableTrait)) {
                continue;
            }
            const auto given = resolve(site.argTypes[i]);
            const auto* argument = std::get_if<NamedType>(&given->kind);
            if (argument && distinctBacking(given) != given) {
                m_shownThroughDistinct[site.callExpr].emplace_back(i, argument->name);
            }
        }
        // Any other trait a distinct type implements itself has no such route: the walker
        // dispatches on the backing value (§14 item 4).
        for (std::size_t i = 0; i < site.argTypes.size() && i < matched.params.size(); ++i) {
            const auto shown = m_shownThroughDistinct.find(site.callExpr);
            if (shown != m_shownThroughDistinct.end() &&
                std::any_of(shown->second.begin(), shown->second.end(), [&](const auto& entry) {
                    return entry.first == i;
                })) {
                continue;
            }
            if (const auto trait = distinctTraitClash(site.argTypes[i], matched.params[i]);
                !trait.empty()) {
                const auto value = resolve(site.argTypes[i]);
                error(
                    diag::Code::DistinctAsTraitValue,
                    i < site.argExprs.size() && site.argExprs[i] ? site.argExprs[i]->location
                                                                 : site.loc,
                    {{"type", typeToString(value)},
                     {"trait", trait},
                     {"backing", typeToString(distinctBacking(value))}});
            }
        }
        // A bare call the prelude's testing DSL answers (its declaration, not one of the program's
        // own): a runtime builtin.
        if (!site.dotCall && isTestBuiltin(site.name, matched)) {
            m_decidedCalls[site.callExpr] = {
                CallKind::Builtin, names::testIntrinsicPath(*names::testBuiltinNamed(site.name))};
        }
        if (site.dotCall && site.name == names::kConversionFunction) {
            noteConversion(site.callExpr, site.loc, matched, site.argTypes);
        }
        m_selectedCallSignatures[site.callExpr] = std::move(selected);
        // A higher-kinded trait's requirement (`map` on an `F<Integer>`, §8.2) names no function:
        // the value it is called on picks the implementation when the call runs, as a trait-typed
        // receiver's does.
        if (!matched.clause && !matched.params.empty() && matched.params[0] &&
            std::holds_alternative<TypeApp>(matched.params[0]->kind)) {
            decideDispatch(site.callExpr, site.name);
            // The stdlib's implementations (List, Optional, Result) answer through the prelude's
            // dispatcher for the name, which picks one by the value; a program defining its own
            // keeps its dispatcher, which falls back to the prelude's.
            if (site.dotCall && m_importedInterfaces) {
                const auto defined = m_receiverSignatures.find(site.name);
                const bool definedHere =
                    defined != m_receiverSignatures.end() &&
                    std::any_of(
                        defined->second.begin(), defined->second.end(), [](const Signature& s) {
                            return s.params.empty() || !s.params[0] ||
                                   !std::holds_alternative<TypeApp>(s.params[0]->kind);
                        });
                const auto providers = m_importedInterfaces->receiverFunctions.find(site.name);
                if (!definedHere && providers != m_importedInterfaces->receiverFunctions.end()) {
                    const int arity = static_cast<int>(site.argTypes.size());
                    for (const auto& provider : providers->second) {
                        if (provider.backendModule == names::kPreludeModule &&
                            provider.backendFunction == site.name &&
                            provider.backendArity == arity) {
                            m_resolvedCalls[site.dotCall] = dispatcherTarget(provider);
                            break;
                        }
                    }
                }
            }
        }
        // A call no imported target took (none, or a `make` function of this program): the
        // receiver's own type may answer it (ownTypeAnswers). ownerOfCall decided the imported
        // ones.
        const auto resolved =
            site.dotCall ? m_resolvedCalls.find(site.dotCall) : m_resolvedCalls.end();
        if (site.dotCall && !site.argTypes.empty() &&
            (resolved == m_resolvedCalls.end() || resolved->second.backendModule.empty()) &&
            !m_decidedCalls.contains(site.callExpr)) {
            if (const auto own = ownTypeAnswers(site.argTypes, site.name)) {
                m_decidedCalls[site.callExpr] = own->decision();
            }
        }
    }
}

auto TypeChecker::typeOfChosen(CallSite& site) -> TypePtr {
    const auto& matched = *site.fullMatches.front();
    if (auto type = retakeOnFirstValue(site)) {
        return *type;
    }
    if (auto type = recordDotTarget(site, matched)) {
        return *type;
    }
    bindArguments(site, matched);
    auto letters = bindLetters(site, matched);
    const auto result = normalizeIntersection(applyLetters(site, matched, letters, matched.result));
    checkChosen(site, matched, letters);
    recordChosen(site, matched, letters, result);
    return result;
}

} // namespace kex::semantic
