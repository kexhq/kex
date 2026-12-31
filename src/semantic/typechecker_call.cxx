// Checking a call (TypeChecker::checkCallCore): the call, and what decides one before its functions are looked up.
#include "../common/mangle.hxx"
#include "typechecker.hxx"
#include "typechecker_call.hxx"
#include "typechecker_internal.hxx"
#include "../ast/function_groups.hxx"
#include "../common/named_arguments.hxx"
#include "../common/source_name.hxx"
#include "../common/well_known.hxx"
#include <algorithm>
#include <functional>

namespace kex::semantic {

using namespace kex::semantic::detail;

auto TypeChecker::checkCallCore(
    const std::string& name,
    const std::vector<TypePtr>& argTypes,
    SourceLocation loc,
    bool isDotCall,
    const ast::DotCall* dotCall,
    const ast::Expr* callExpr,
    const std::vector<const ast::Expr*>* argumentExprs) -> TypePtr {
    CallSite site{*this, name, loc, isDotCall, dotCall, callExpr, argumentExprs, argTypes};
    // What decides the call without looking for a function of its name.
    if (auto type = typeOfOpenReceiver(site)) {
        return *type;
    }
    layOutArguments(site);
    if (auto type = typeFromReceiver(site)) {
        return *type;
    }
    if (auto type = typeFromScope(site)) {
        return *type;
    }
    // Every function of the name in reach, as one list (`site.sigs`).
    if (auto type = findUserFunctions(site)) {
        return *type;
    }
    if (auto type = typeOfField(site)) {
        return *type;
    }
    findImportedFunctions(site);
    if (auto type = narrowImportedFunctions(site)) {
        return *type;
    }
    if (auto type = mergeCandidates(site)) {
        return *type;
    }
    if (!site.sigs) {
        return typeWithoutCandidates(site);
    }
    // Which of them take these arguments, and which of those is meant.
    if (auto type = placeNamedArguments(site)) {
        return *type;
    }
    if (auto type = typeBeforeMatching(site)) {
        return *type;
    }
    matchCandidates(site);
    narrowMatches(site);
    if (auto type = chooseMatch(site)) {
        return *type;
    }
    if (!site.fullMatches.empty()) {
        return typeOfChosen(site);
    }
    return site.arityMatches.empty() ? reportArityMismatch(site) : reportMismatch(site);
}

auto TypeChecker::typeOfOpenReceiver(CallSite& site) -> std::optional<TypePtr> {
    // A call on an unannotated parameter is what its function asks of the arguments passed for it;
    // a call to a function of this program is judged against what it asks, once every function has
    // been checked (reportUnmetDemands, kexhq/kex#782).
    if (site.isDotCall && !site.argTypes.empty()) {
        if (const auto* var = std::get_if<TypeVar>(&resolve(site.argTypes[0])->kind)) {
            if (const auto owner = m_unannotatedParamOwner.find(var->id);
                owner != m_unannotatedParamOwner.end()) {
                m_parameterDemands[owner->second.first][owner->second.second].insert(site.name);
            }
        }
    }
    if (m_userSignatures.contains(site.name)) {
        m_demandedCalls.push_back(
            {site.name, site.name + "/" + std::to_string(site.argTypes.size()), site.argTypes,
             site.loc});
    }
    // A receiver whose type is a variable the function's signature writes is any type: only a
    // function taking any receiver applies (`a.showValue`), not String's `upperCase` on `a: A`
    // (kexhq/kex#644). A written `Any` is the top type (decision 7): what holds of it is what holds
    // of every value, so the same rule applies. `value.upperCase` on an Any compiled, and failed at
    // run time on anything but a String.
    if (site.isDotCall && !site.argTypes.empty()) {
        const auto receiver = resolve(site.argTypes.front());
        const auto* var = std::get_if<TypeVar>(&receiver->kind);
        // The letters of a generic `make Box<T>` too: its bodies are written for every `T`, and
        // `@item.pretty` failed at run time for a `Box<String>` (kexhq/kex#646).
        std::string makeLetter;
        if (var && m_inMakeBlock && !m_currentTrait) {
            for (const auto& [written, variable] : m_currentMakeTargetVars) {
                if (const auto id = typeVariableId(resolve(variable)); id && *id == var->id) {
                    makeLetter = written;
                }
            }
        }
        const bool rigid = var && (m_rigidVars.contains(var->id) || !makeLetter.empty());
        const bool writtenAny = isAny(receiver);
        if (rigid || writtenAny) {
            const auto takesAny = [&](const Signature& signature) {
                if (signature.params.empty()) {
                    return false;
                }
                const auto first = resolve(signature.params.front());
                const auto* open = std::get_if<TypeVar>(&first->kind);
                // A trait bound takes it too: Showable and Inspectable hold of every value
                // (`"${a}"`, `a.inspected`). `Any` is Unknown.
                return isUnknown(first) || std::holds_alternative<ConstrainedType>(first->kind) ||
                       (open && (isGenericLetter(*open) || (var && open->id == var->id)));
            };
            bool anyTakes = false;
            for (const auto* imported : importedCandidates(site.name)) {
                anyTakes = anyTakes || takesAny(imported->signature);
            }
            for (const auto* table : {&m_receiverSignatures, &m_userSignatures}) {
                if (const auto found = table->find(site.name); found != table->end()) {
                    anyTakes = anyTakes ||
                               std::any_of(found->second.begin(), found->second.end(), takesAny);
                }
            }
            if (!anyTakes) {
                if (rigid) {
                    error(
                        diag::Code::NotDefinedForEveryType, site.loc,
                        {{"name", sourceName(site.name)},
                         {"type", makeLetter.empty() ? m_rigidVars.at(var->id) : makeLetter}});
                } else {
                    error(diag::Code::AnyNotNarrowed, site.loc, {{"name", sourceName(site.name)}});
                }
                return Type::unknown();
            }
        }
    }
    // A field of a structural record answers a call on it before any function of the same name
    // another type has (`r.name`).
    if (site.isDotCall && site.argTypes.size() == 1 && !kex::mangle::hasScope(site.name)) {
        if (auto field = structuralField(resolve(site.argTypes.front()), site.name)) {
            if (site.callExpr) {
                m_decidedCalls[site.callExpr] = {
                    CallKind::FieldRead, typeToString(resolve(site.argTypes.front()))};
            }
            return field;
        }
    }
    return std::nullopt;
}

auto TypeChecker::layOutArguments(CallSite& site) -> void {
    // Laid out as the callers lay out argTypes: positional arguments, then named ones as written,
    // then the block, which is never a literal.
    const auto layOut = [&](const auto& call, const ast::Expr* receiver) {
        site.argExprs = writtenArgs(call, receiver);
        if (call.block) {
            site.argExprs.push_back(nullptr);
        }
    };
    if (site.dotCall) {
        layOut(*site.dotCall, site.dotCall->receiver.get());
        if (site.argExprs.size() == site.argTypes.size() + 1) {
            site.argExprs.erase(site.argExprs.begin());
        }
    } else if (site.callExpr) {
        if (const auto* call = std::get_if<ast::FunctionCall>(&site.callExpr->kind)) {
            layOut(*call, nullptr);
        }
    } else if (site.argumentExprs) {
        site.argExprs = *site.argumentExprs;
    }
    if (site.argExprs.size() != site.argTypes.size()) {
        site.argExprs.clear();
    }
}

auto TypeChecker::selectedTypeArgument(CallSite& site, std::size_t i, const TypePtr& param)
    -> TypePtr {
    const auto* wanted = std::get_if<NamedType>(&resolve(param)->kind);
    if (!wanted || wanted->name != kex::names::kTypeRecord || wanted->typeArgs.size() != 1 ||
        i >= site.argExprs.size() || !site.argExprs[i]) {
        return nullptr;
    }
    // Decided already, with the element types the name leaves out: `Optional` in `Optional.zero` is
    // the `Type<A?>` its `make` is for.
    if (m_calledTypeValues.contains(site.argExprs[i])) {
        return nullptr;
    }
    // A written type (`to([Integer])`, `to(List<Integer>)`) is the call's `targetType`; its
    // argument names only the head.
    TypePtr named;
    if (site.dotCall && site.dotCall->targetType && !site.dotCall->args.empty() &&
        site.argExprs[i] == site.dotCall->args.front().get()) {
        std::unordered_map<std::string, TypePtr> generics;
        named = resolveTypeExpr(*site.dotCall->targetType, generics);
        // The argument is the whole type as a value, its element types too: `["a", 1].to([String])`
        // is None (kexhq/kex#1011), which the head alone (`List`) cannot tell.
        if (named) {
            m_typeMap[site.argExprs[i]] = Type::named(kex::names::kTypeRecord, {named});
        }
    } else if (const auto* written = std::get_if<ast::UpperIdentifier>(&site.argExprs[i]->kind);
               written && namesKnownType(written->name)) {
        // Only a name that IS a type: a constant (`EARLIEST_YEAR`) passed where a `Type<X>` may go
        // is a value, not an unknown type.
        named = typeNameReference(*site.argExprs[i]);
    }
    return named ? Type::named(kex::names::kTypeRecord, {named}) : nullptr;
}

auto TypeChecker::argumentFit(CallSite& site, std::size_t i, const TypePtr& writtenParam)
    -> ArgFit {
    // A trait default's `This` past the receiver is the receiver's type at this call: `15.clamp(0,
    // 10)` takes Integers, and so does `clamp(15, 0, 10)`, the same call written without the dot.
    auto param = writtenParam;
    if (i > 0 && !site.argTypes.empty() && isThisPlaceholder(resolve(param))) {
        const auto receiver = resolve(site.argTypes[0]);
        if (!isUndetermined(receiver)) {
            // Numbers order across the tower: `max(1, 2.5)` compares an Integer with a Float, and
            // answers their join.
            if (i < site.argTypes.size() && isNumericType(receiver) &&
                isNumericType(resolve(site.argTypes[i]))) {
                return ArgFit::Type;
            }
            param = receiver;
        }
    }
    if (auto selected = selectedTypeArgument(site, i, param)) {
        // A name that is a value of its own (`Parser`) is one before it is the type it names.
        return !argMatchesParam(selected, param)          ? ArgFit::None
               : argMatchesParam(site.argTypes[i], param) ? ArgFit::Type
                                                          : ArgFit::Literal;
    }
    if (i < site.argExprs.size() && site.argExprs[i] &&
        literalOutsideSet(*site.argExprs[i], param)) {
        return ArgFit::None;
    }
    // An Optional receiver is not the value it may hold: `xs[1].ok?` on a `Result?` reached
    // Result's `ok?`, which the walker then could not run. Its functions are the Optional's own, or
    // ones open to any type.
    if (site.isDotCall && i == 0 && i < site.argTypes.size()) {
        const auto receiver = resolve(site.argTypes[0]);
        const auto wanted = resolve(param);
        const auto* named = std::get_if<NamedType>(&wanted->kind);
        const bool otherHead = (named && !isTrait(named->name) && !isThisPlaceholder(wanted)) ||
                               std::holds_alternative<PrimitiveType>(wanted->kind) ||
                               std::holds_alternative<ListType>(wanted->kind);
        if (std::holds_alternative<OptionalType>(receiver->kind) && otherHead) {
            return ArgFit::None;
        }
    }
    return argFit(site.argTypes[i], param, site.argExprs, i);
}

auto TypeChecker::argumentFits(CallSite& site, std::size_t i, const TypePtr& writtenParam) -> bool {
    return argumentFit(site, i, writtenParam) != ArgFit::None;
}

auto TypeChecker::typeFromReceiver(CallSite& site) -> std::optional<TypePtr> {
    // A field promised by an open record is known more specifically than an unrelated global/UFCS
    // function with the same name. Concrete record fields already receive this priority later;
    // structural receivers need it here because they have no nominal registry entry to trigger that
    // path.
    if (site.isDotCall && site.argTypes.size() == 1) {
        auto structuralField = [&](const auto& self, const TypePtr& type) -> TypePtr {
            auto resolved = resolve(type);
            if (auto* record = std::get_if<RecordType>(&resolved->kind)) {
                for (const auto& [fieldName, fieldType] : record->fields) {
                    if (fieldName == site.name) {
                        return fieldType;
                    }
                }
            }
            if (auto* intersection = std::get_if<IntersectionType>(&resolved->kind)) {
                for (const auto& member : intersection->members) {
                    if (auto found = self(self, member)) {
                        return found;
                    }
                }
            }
            return nullptr;
        };
        if (auto field = structuralField(structuralField, site.argTypes.front())) {
            return field;
        }
    }
    if (site.isDotCall && !site.argTypes.empty()) {
        auto receiver = resolve(site.argTypes.front());
        // A receiver known only by its trait (`s: Shape`) answers from the trait itself: a required
        // function by its declared signature, a default one gradually (defaults carry no signature
        // — see TraitDef::defaultFunctions). Left to the overload lookup below, the call bound to
        // whichever implementer declared the name — `describe expects argument 1 to be Rectangle,
        // but got Shape` for a default that only Rectangle overrides. The same for a list of mixed
        // implementers, whose element type is joined to the trait as a plain name (`[Circle {..},
        // Rectangle {..}]` is `[Shape]`). `this` in a trait's default answers to that trait's
        // requirements.
        if (m_currentTrait && isThisPlaceholder(receiver)) {
            for (const auto& required : m_currentTrait->requiredFunctions) {
                if (required.name == site.name &&
                    missesRequiredArity(required, site.argTypes.size(), site.name, site.loc)) {
                    return required.result;
                }
            }
            // One of the trait's own defaults takes what one of its clauses does: `this.repeat()`
            // beside `let repeat(n: Integer)` is a missing argument, which went through to the run
            // time.
            if (const auto defaults = m_traitDefaults.find(m_currentTrait->name);
                defaults != m_traitDefaults.end()) {
                bool defined = false;
                bool fits = false;
                std::size_t most = 0;
                for (const auto* function : defaults->second) {
                    if (!function || function->name != site.name) {
                        continue;
                    }
                    for (const auto& clause : function->clauses) {
                        defined = true;
                        const bool explicitReceiver = ast::takesReceiverPattern(clause);
                        const std::size_t receivers = explicitReceiver ? 0 : 1;
                        std::size_t least = clause.params.size();
                        while (least > 0 && clause.params[least - 1].defaultValue) {
                            least--;
                        }
                        const auto upper = clause.params.size() + receivers;
                        most = std::max(most, upper);
                        fits = fits || (site.argTypes.size() >= least + receivers &&
                                        site.argTypes.size() <= upper);
                    }
                }
                if (defined && !fits) {
                    error(
                        diag::Code::WrongArgumentCount, site.loc,
                        {{"name", sourceName(site.name)},
                         {"expected", std::to_string(most)},
                         {"actual", std::to_string(site.argTypes.size())}});
                    return Type::unknown();
                }
            }
            // A requirement called on `this` answers what it is required to: `this.price * 2` under
            // `price :> Integer` is an Integer.
            for (const auto& required : m_currentTrait->requiredFunctions) {
                if (required.name == site.name &&
                    site.argTypes.size() == requirementArity(required) && required.result &&
                    isConcreteValue(resolve(required.result)) &&
                    !containsTypeVariable(resolve(required.result)) &&
                    !isThisPlaceholder(resolve(required.result))) {
                    if (site.callExpr) {
                        m_decidedCalls[site.callExpr] = {
                            CallKind::TraitFunction, m_currentTrait->name};
                    }
                    return required.result;
                }
            }
        }
        // The traits it is known by: one, or each of a bound's (`T is Speaker & Mover`).
        std::vector<std::string> receiverTraits;
        if (auto* constrained = std::get_if<ConstrainedType>(&receiver->kind)) {
            receiverTraits.push_back(constrained->traitName);
        } else if (auto* named = std::get_if<NamedType>(&receiver->kind);
                   named && named->typeArgs.empty() && !m_recordFields.count(named->name) &&
                   !m_adtVariants.count(named->name)) {
            receiverTraits.push_back(named->name);
        } else if (auto* intersection = std::get_if<IntersectionType>(&receiver->kind)) {
            for (const auto& member : intersection->members) {
                if (auto* part = std::get_if<NamedType>(&member->kind)) {
                    receiverTraits.push_back(part->name);
                } else if (auto* bound = std::get_if<ConstrainedType>(&member->kind)) {
                    receiverTraits.push_back(bound->traitName);
                }
            }
        }
        // A function the receiver's trait requires or defaults: dispatched on the value at run
        // time, through that trait.
        const auto viaTrait = [&](const std::string& trait) {
            if (site.callExpr) {
                m_decidedCalls[site.callExpr] = {CallKind::TraitFunction, trait};
            }
        };
        for (const auto& receiverTrait : receiverTraits) {
            if (const TraitDef* trait = m_traits.get(receiverTrait)) {
                for (const auto& required : trait->requiredFunctions) {
                    if (required.name == site.name &&
                        site.argTypes.size() == requirementArity(required)) {
                        viaTrait(receiverTrait);
                        return substituteThis(required.result, receiver);
                    }
                }
                if (std::find(
                        trait->defaultFunctions.begin(), trait->defaultFunctions.end(),
                        site.name) != trait->defaultFunctions.end()) {
                    viaTrait(receiverTrait);
                    // What the default answers, when its body says one type that does not follow
                    // the value (`doubled` is an Integer).
                    if (const auto functions = m_receiverSignatures.find(site.name);
                        functions != m_receiverSignatures.end()) {
                        for (const auto& signature : functions->second) {
                            const auto owner = signature.clause
                                                   ? m_traitDefaultClauses.find(signature.clause)
                                                   : m_traitDefaultClauses.end();
                            if (owner == m_traitDefaultClauses.end() ||
                                owner->second != trait->name ||
                                signature.params.size() != site.argTypes.size() ||
                                !signature.result) {
                                continue;
                            }
                            const auto result = resolve(signature.result);
                            // Not decided yet (its body comes later): the pending result, which the
                            // checks of its uses wait for.
                            if (const auto pending = typeVariableId(result);
                                pending && m_pendingResultVars.contains(*pending)) {
                                return result;
                            }
                            if (isConcreteValue(result) && !containsTypeVariable(result) &&
                                !anyType(result, [&](const TypePtr& node) {
                                    return isThisPlaceholder(node);
                                })) {
                                return result;
                            }
                        }
                    }
                    return Type::unknown();
                }
            }
        }
        for (const auto& receiverTrait : receiverTraits) {
            if (const TraitDef* trait = m_traits.get(receiverTrait)) {
                for (const auto& required : trait->requiredFunctions) {
                    if (required.name == site.name &&
                        missesRequiredArity(required, site.argTypes.size(), site.name, site.loc)) {
                        return required.result;
                    }
                }
            }
        }
    }
    return std::nullopt;
}

auto TypeChecker::typeFromScope(CallSite& site) -> std::optional<TypePtr> {
    // A local function binding (`let f(x) ...` inside an expression block) is represented as a
    // FuncType variable rather than a top-level FunctionDef signature. Resolve it before consulting
    // global overloads.
    if (!site.isDotCall && !kex::mangle::hasScope(site.name)) {
        auto local = lookupVar(site.name);
        auto resolvedLocal = local ? resolve(local) : nullptr;
        // A binding in scope shadows every function of its name, typed or not: `let applyTo(f, x) =
        // f(x)` calls the value `f` holds, and `Just(rule) => rule()` the `Block<DateTime>` `rule`
        // holds.
        if (resolvedLocal && site.callExpr) {
            m_decidedCalls[site.callExpr] = {CallKind::ValueCall, site.name};
            // Where the called binding is, as for a name read (tooling's hover and go-to-definition
            // on `f` in `f(2)`).
            if (const auto* binding = bindingOf(site.name);
                m_recordsNames && binding && binding->line > 0) {
                m_localDefinitions[site.callExpr] = {
                    site.callExpr->location.file, binding->line, binding->column};
            }
        }
        if (resolvedLocal) {
            if (auto* function = std::get_if<FuncType>(&resolvedLocal->kind)) {
                // A call through a local bound by a bare `~name` capture (`let f = ~greet`) carries
                // only positional param TYPES in `function` — no names. `argTypes` here is
                // positional args followed by named-arg types in the call site's WRITTEN order,
                // which is not necessarily `greet`'s declared order. Reorder by `greet`'s real
                // parameter names before comparing positionally, so `f(loud: true, name: "Ada")`
                // doesn't silently check `loud` against `greet`'s first param and vice versa
                // (kexhq/kex#309).
                std::vector<TypePtr> reordered;
                const std::vector<TypePtr>* effective = &site.argTypes;
                const auto* call =
                    site.callExpr ? std::get_if<ast::FunctionCall>(&site.callExpr->kind) : nullptr;
                if (call && !call->namedArgs.empty()) {
                    const std::vector<std::string>* paramNames = nullptr;
                    if (auto origin = m_curryOrigin.find(site.name);
                        origin != m_curryOrigin.end()) {
                        if (auto sigs = m_userSignatures.find(origin->second);
                            sigs != m_userSignatures.end()) {
                            for (const auto& sig : sigs->second) {
                                if (sig.params.size() == function->params.size() &&
                                    sig.paramNames.size() == sig.params.size()) {
                                    paramNames = &sig.paramNames;
                                    break;
                                }
                            }
                        }
                    }
                    if (paramNames) {
                        reordered.assign(function->params.size(), nullptr);
                        std::vector<bool> filled(function->params.size(), false);
                        for (size_t i = 0; i < call->namedArgs.size(); ++i) {
                            const auto& label = call->namedArgs[i].first;
                            for (size_t p = 0; p < paramNames->size(); ++p) {
                                if ((*paramNames)[p] == label &&
                                    call->args.size() + i < site.argTypes.size()) {
                                    reordered[p] = site.argTypes[call->args.size() + i];
                                    filled[p] = true;
                                    break;
                                }
                            }
                        }
                        size_t next = 0;
                        for (size_t i = 0; i < call->args.size() && i < site.argTypes.size(); ++i) {
                            while (next < reordered.size() && filled[next]) {
                                next++;
                            }
                            if (next >= reordered.size()) {
                                break;
                            }
                            reordered[next] = site.argTypes[i];
                            filled[next] = true;
                            next++;
                        }
                        if (std::all_of(filled.begin(), filled.end(), [](bool b) { return b; })) {
                            effective = &reordered;
                        }
                    }
                }
                if (function->params.size() != effective->size()) {
                    error(
                        diag::Code::WrongArgumentCount, site.loc,
                        {{"name", sourceName(site.name)},
                         {"expected", std::to_string(function->params.size())},
                         {"actual", std::to_string(effective->size())}});
                    return function->result;
                }
                for (size_t i = 0; i < effective->size(); ++i) {
                    if ((*effective)[i] && !argMatchesParam((*effective)[i], function->params[i])) {
                        typeMismatch(site.loc, function->params[i], (*effective)[i]);
                    }
                }
                // `let f = { |x| x }`: what `f(1)` answers is an Integer, not the block's own open
                // type, which passed for a String.
                std::unordered_map<int, TypePtr> passed;
                for (size_t i = 0; i < effective->size(); ++i) {
                    const auto argument =
                        (*effective)[i] ? resolvedThroughout((*effective)[i]) : nullptr;
                    if (argument && isConcreteValue(argument) && !containsOpenType(argument)) {
                        bindHintVars(
                            resolvedThroughout(function->params[i]), argument, passed,
                            [&](const TypePtr& t) { return mergedApplications(t); });
                    }
                }
                std::erase_if(passed, [&](const auto& entry) {
                    return m_rigidVars.contains(entry.first) || entry.first < 0;
                });
                if (passed.empty()) {
                    return function->result;
                }
                const std::function<TypePtr(const TypePtr&)> atCall =
                    [&](const TypePtr& type) -> TypePtr {
                    if (const auto id = typeVariableId(type)) {
                        const auto found = passed.find(*id);
                        return found == passed.end() ? type : found->second;
                    }
                    return mapTypeChildren(type, atCall);
                };
                return atCall(resolvedThroughout(function->result));
            }
        }
        // The binding's type is still an inference variable — an unannotated
        // parameter that the body CALLS, as in `let applyTo(f, x) = f(x)`.
        // The call is itself the evidence that the variable is a function, so
        // bind it to one built from the argument types and a fresh result.
        // Without this the call answered `Any`, and `applyTo` inferred
        // `A -> B -> Any` instead of `(A -> B) -> A -> B`.
        //
        // Two gates, and both matter:
        //
        //  - a NEGATIVE id is an annotated signature's generic placeholder,
        //    instantiated per call site by bindGenerics. Binding one in the
        //    global substitution would leak one call's argument types into
        //    every other call of that signature;
        //  - a variable older than this clause's mark is not this clause's to
        //    constrain. Inference variables live in one substitution shared by
        //    the whole program, so one reached through an earlier
        //    instantiation can also stand for a binding elsewhere — writing a
        //    function type into it types that unrelated binding as a function.
        //    Only what this clause created is safe, which is the same rule
        //    generalizeSignature quantifies by.
        if (resolvedLocal) {
            if (auto* var = std::get_if<TypeVar>(&resolvedLocal->kind);
                var && isInferenceVariable(*var) && var->id >= m_clauseVarMark) {
                auto result = freshTypeVar();
                const auto called = Type::func(site.argTypes, result);
                // `f(f)`: the function's type would be one of its own parameters' — an infinite
                // type (kexhq/kex#1233).
                if (occursIn(var->id, called)) {
                    error(diag::Code::InfiniteFunctionType, site.loc, {{"name", site.name}});
                    return Type::unknown();
                }
                unifyVar(var->id, called);
                return result;
            }
            // A binding that holds a value no call applies to: `let n = 3` then `n()`, or
            // `f().try()`, which the parser reads as `let _chainN = f().try; _chainN()`. Nothing
            // else in scope takes the call, so it fell through and was accepted, and both backends
            // then failed on it (`badfun`).
            const auto& kind = resolvedLocal->kind;
            if (std::holds_alternative<PrimitiveType>(kind) ||
                std::holds_alternative<SizedIntType>(kind) ||
                std::holds_alternative<SizedFloatType>(kind) ||
                std::holds_alternative<TupleType>(kind) || std::holds_alternative<ListType>(kind) ||
                std::holds_alternative<MapType>(kind) ||
                std::holds_alternative<OptionalType>(kind) ||
                std::holds_alternative<RecordType>(kind)) {
                const bool chained = site.name.starts_with("_chain");
                error(
                    diag::Code::ValueCalledLikeFunction, site.loc,
                    {{"what", chained ? std::string("the value before `(`")
                                      : "`" + sourceName(site.name) + "`"},
                     {"type", typeToString(resolvedLocal)}});
                return Type::unknown();
            }
        }
    }
    return std::nullopt;
}

} // namespace kex::semantic
