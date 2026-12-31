// Checking one clause of a function (TypeChecker::checkClause).
#include "ast/pattern_names.hxx"
#include "../common/signature_params.hxx"
#include "../ast/clone.hxx"
#include "typechecker.hxx"
#include "typechecker_definition.hxx"
#include "alias_cycles.hxx"
#include "make_owners.hxx"
#include "make_value_test.hxx"
#include "../common/stack_guard.hxx"
#include "collect_pass.hxx"
#include "declaration_validator.hxx"
#include "module_rules.hxx"
#include "../common/runtime_dir.hxx"
#include "../common/well_known.hxx"
#include "typechecker_internal.hxx"
#include "exhaustiveness.hxx"
#include <algorithm>
#include <deque>
#include <filesystem>
#include <map>
#include <utility>

namespace kex::semantic {

using namespace kex::semantic::detail;

namespace {

// Whether the parameter's pattern says what type it takes.
auto namesItsOwnType(const ast::Param& param) -> bool {
    if (!param.pattern || !*param.pattern) {
        return false;
    }
    const auto& kind = (*param.pattern)->kind;
    if (const auto* record = std::get_if<ast::RecordPattern>(&kind)) {
        return !record->typeName.empty();
    }
    return std::holds_alternative<ast::TypePattern>(kind);
}

} // namespace

auto TypeChecker::checkClause(DefinitionCheck& definition, std::size_t ci) -> void {
    ClauseCheck body{definition.def.clauses[ci], ci};
    body.contract = definition.declared                      ? definition.declared
                    : ci < definition.clauseContracts.size() ? definition.clauseContracts[ci]
                                                             : nullptr;
    // Every inference variable from here on belongs to THIS clause, and is the clause's to quantify
    // over once its body is checked. Anything older is an enclosing inference's — see
    // generalizeSignature.
    body.typeVarMark = m_nextTypeVar;
    // Published for checkCall, which needs the same "created by this clause" test to decide whether
    // calling a variable-typed binding may constrain that variable to a function type. Restored on
    // every exit from the clause, including the nested definitions inside it.
    struct ClauseVarMark {
        int& slot;
        int previous;
        ~ClauseVarMark() {
            slot = previous;
        }
    } clauseVarMark{m_clauseVarMark, m_clauseVarMark};
    struct RestoreOpenParameters {
        bool& slot;
        bool saved;
        ~RestoreOpenParameters() {
            slot = saved;
        }
    } openParameters{m_openParameters, std::exchange(m_openParameters, false)};
    m_clauseVarMark = body.typeVarMark;
    pushScope();
    enterClause(definition, body);
    bindClauseParameters(definition, body);
    checkClauseBody(definition, body);
    checkClauseExits(definition, body);
    checkClauseReturns(definition, body);
    checkClauseResult(definition, body);
    recordClause(definition, body);
}

auto TypeChecker::enterClause(DefinitionCheck& definition, ClauseCheck& body) -> void {
    const auto& def = definition.def;
    if (m_inMakeBlock && m_currentMakeType) {
        auto receiver = resolve(m_currentMakeType);
        if (auto* named = std::get_if<NamedType>(&receiver->kind);
            named && (findRecordFields(*named) != m_recordFields.end())) {
            defineVar("new", m_currentMakeType, {.isVar = true, .implicit = true});
        }
    }
    // A slot's implicit names besides `this` and `new`: `self`, the server's own handle, and in a
    // slot that may answer later (`-> Reply<T>`), `sender`, the sender waiting for the answer.
    const auto slotResult = resolve(definition.returnType);
    const auto* slotReply =
        def.isSlot && !def.isAsync ? std::get_if<NamedType>(&slotResult->kind) : nullptr;
    const bool replySlot =
        slotReply && slotReply->name == kex::names::kReplyType && slotReply->typeArgs.size() == 1;
    body.servingHandler = def.isSlot || def.hook != ast::ServingHook::None;
    if (body.servingHandler && m_currentMakeType) {
        defineVar(
            "self", Type::named(kex::names::kServerType, {m_currentMakeType}),
            {.isVar = false, .implicit = true});
    }
    if (replySlot) {
        defineVar(
            "sender", Type::named("Sender", {slotReply->typeArgs.front()}),
            {.isVar = false, .implicit = true});
    }
    body.previousCastSlot = m_inCastSlot;
    m_inCastSlot = def.isSlot && def.isAsync;
    body.previousSlot = m_currentSlot;
    body.previousSlotReplies = m_currentSlotReplies;
    m_currentSlot = body.servingHandler ? def.name : std::string{};
    m_currentSlotReplies = replySlot;
    body.genericVars = m_currentMakeTargetVars;
}

auto TypeChecker::bindClauseParameters(DefinitionCheck& definition, ClauseCheck& body) -> void {
    const auto& def = definition.def;
    const auto& clause = body.clause;
    for (size_t pi = 0; pi < clause.params.size(); pi++) {
        const auto& param = clause.params[pi];
        // A bare type name takes that type as a value, whatever says what the parameter's type is
        // (`to : A -> Type<T> -> T?` for `let to(value, String)`).
        if (auto selector = typeSelectorParameter(param)) {
            m_typeSelectorPatterns[param.pattern->get()] = std::move(selector);
        }
        // Use declared param type if available and the annotation covers this position; fall back
        // to inline annotation or fresh TypeVar.
        TypePtr paramType;
        if (body.contract && pi < body.contract->params.size() && !param.type) {
            paramType = body.contract->params[pi];
        } else if (
            definition.requirement && pi >= definition.requirementOffset &&
            pi - definition.requirementOffset < definition.requirement->params.size() &&
            !param.type && !param.pattern && param.name) {
            // A trait's requirement types what its implementation leaves unwritten: `foul
            // read(path)` implementing FS.File's `read : FilePath -> ...` takes a FilePath, as the
            // guide says ("the trait already types them").
            paramType = resolve(bindThis(
                definition.requirement->params[pi - definition.requirementOffset],
                m_currentMakeType));
        } else if (auto literal = literalParameterType(clause, param)) {
            paramType = std::move(literal);
        } else if (
            !param.type && !param.signatureType && !namesItsOwnType(param) &&
            pi < definition.siblingParamContracts.size() && definition.siblingParamContracts[pi]) {
            // A parameter that already says what it takes belongs to that clause, not to a sibling
            // clause's annotation: `Query.from` takes a list in one declaration and a Map in the
            // next, and `respond(JSON { status, body }, route)` a JSON beside a `respond(reply:
            // String, route)`.
            paramType = definition.siblingParamContracts[pi];
        } else if (const auto patternAdt = !param.type && pi > 0 && param.pattern
                                               ? receiverPatternAdt(**param.pattern)
                                               : std::string{};
                   !patternAdt.empty()) {
            // `@TimeUnit.Hour` after the receiver (`let *(@Watt, @TimeUnit.Hour)`): a value of the
            // type its constructor builds, TimeUnit here.
            paramType = Type::named(patternAdt);
        } else if (
            !param.type && param.pattern && !(pi == 0 && definition.receiverIsFirstParam) &&
            !constructorPatternType(**param.pattern).empty()) {
            // A parameter matched by a constructor (`area(Circle(r))`) is of the type the
            // constructor builds. Left a fresh variable, the clauses generalized to `A -> Float`,
            // and `xs.map(area)` was typed from nothing (kexhq/kex#753).
            paramType = Type::named(constructorPatternType(**param.pattern));
        } else if (
            !param.type && pi == 0 && definition.receiverIsFirstParam && m_currentMakeType &&
            param.pattern &&
            (std::holds_alternative<ast::RecordPattern>((*param.pattern)->kind) ||
             std::holds_alternative<ast::ThisPattern>((*param.pattern)->kind))) {
            // A receiver destructured in place (`let distance({ x: x1, y: y1 }, other)`), or
            // matched as the explicit receiver (`let factor(@Px)` in `make CssUnit`), IS the make
            // target, so its fields bind with their declared types. A fresh variable left them to
            // arithmetic, which generalized `x1 * x1` to a bare `N` that `Float.sqrt` then
            // rejected.
            paramType = m_currentMakeType;
        } else if (param.type) {
            paramType = resolveTypeExpr(**param.type, body.genericVars);
            // A separate annotation is what callers are checked against: the definition must take
            // what it lets them pass. `double : Integer -> Integer` over `let double(n: String)`
            // was called with 4 (kexhq/kex#791).
            if (definition.declared && def.clauses.size() == 1 &&
                pi < definition.declared->params.size() &&
                definition.declared->params.size() == clause.params.size() &&
                definition.scopedDeclared != m_scopedDeclaredSignatures.end() &&
                definition.scopedDeclared->second.size() == 1) {
                const auto said = resolve(definition.declared->params[pi]);
                const auto written = resolve(paramType);
                if (isConcreteValue(said) && !containsTypeVariable(said) &&
                    isConcreteValue(written) && !containsTypeVariable(written) &&
                    !argMatchesParam(said, written)) {
                    error(
                        diag::Code::AnnotationParamDisagrees, (*param.type)->location,
                        {{"name", def.name},
                         {"param", param.name.value_or("_")},
                         {"declared", typeToString(said)},
                         {"written", typeToString(written)}});
                }
            }
            if (definition.requirement && pi >= definition.requirementOffset &&
                pi - definition.requirementOffset < definition.requirement->params.size()) {
                if (const auto passed = resolve(bindThis(
                        definition.requirement->params[pi - definition.requirementOffset],
                        m_currentMakeType));
                    passed && isConcreteOrBound(passed) && !isUndetermined(resolve(paramType)) &&
                    !argMatchesParam(passed, paramType)) {
                    error(
                        diag::Code::RequiredParamType, (*param.type)->location,
                        {{"name", def.name},
                         {"expected", typeToString(passed)},
                         {"param", param.name.value_or("_")},
                         {"actual", typeToString(paramType)}});
                }
            }
        } else if (auto selector = typeSelectorParameter(param)) {
            paramType = std::move(selector);
        } else {
            paramType = freshTypeVar();
            m_openParameters = true;
            if (auto* var = std::get_if<TypeVar>(&paramType->kind)) {
                m_unannotatedParamVars.insert(var->id);
                // A free function of one clause: what its body calls on this parameter is asked of
                // every argument passed for it. Several clauses may each take another shape, and a
                // `make` function's parameters sit beside an implicit receiver.
                if (!m_inMakeBlock && def.clauses.size() == 1 && !def.name.empty()) {
                    m_unannotatedParamOwner[var->id] = {
                        def.name + "/" + std::to_string(clause.params.size()), pi};
                }
            }
        }
        body.paramTypes.push_back(paramType);
        if (param.name.has_value() && *param.name != "_") {
            // Only a written type: an unannotated parameter takes what each call passes
            // (`twice(2)`, `twice(2.5)`).
            if (param.type || param.signatureType) {
                m_parameterTypes[&param] = paramType;
            }
            defineVar(
                *param.name, paramType, {false, false, param.location.line, param.location.column});
            if (m_recordsNames && param.location.line > 0) {
                m_bindingSites.emplace_back(*param.name, param.location);
                m_patternBindings.push_back({*param.name, param.location, paramType});
            }
        }
        if (param.pattern) {
            bindPatternVars(**param.pattern, paramType);
        }
        if ((param.type || param.signatureType) && !declaredTraitOf(paramType).empty()) {
            m_traitTypedParameters.insert(&param);
        }
        // A parameter declared as a trait is passed with its dictionary.
        if (param.type && *param.type &&
            std::holds_alternative<ast::TypeName>((*param.type)->kind)) {
            if (auto trait = declaredTraitOf(paramType); !trait.empty()) {
                m_parameterTraits[&param] = std::move(trait);
            }
        }
        if (param.defaultValue && *param.defaultValue) {
            auto actual = resolve(inferExpr(**param.defaultValue));
            if (!std::holds_alternative<UnknownType>(actual->kind) &&
                !std::holds_alternative<TypeVar>(actual->kind) &&
                !argMatchesParam(actual, paramType) &&
                !literalCoercesTo(**param.defaultValue, paramType)) {
                typeMismatch((*param.defaultValue)->location, paramType, actual);
            }
            settleLiterals(**param.defaultValue, paramType);
        }
    }
    if (definition.declared && definition.declared->params.size() != clause.params.size()) {
        bool hasMatchingAnnotation = false;
        auto it = m_annotationArities.find(definition.declarationKey);
        if (it != m_annotationArities.end()) {
            hasMatchingAnnotation = it->second.count(clause.params.size()) > 0;
        }
        // A clause of the declared arity elsewhere makes this one an overload the declaration does
        // not describe (`printLine` beside `printLine(msg)`), not a declaration that disagrees with
        // it.
        if (!hasMatchingAnnotation && !definedWithArity(def, definition.declared->params.size()) &&
            m_diagnostics) {
            warning(
                diag::Code::AnnotationArityMismatch, def.location,
                {{"name", def.name},
                 {"declared", std::to_string(definition.declared->params.size())},
                 {"actual", std::to_string(clause.params.size())}});
        }
    }
}

auto TypeChecker::checkClauseBody(DefinitionCheck& definition, ClauseCheck& body) -> void {
    const auto& def = definition.def;
    const auto& clause = body.clause;
    // The `.try`s of this clause's own body (not a block's, not a `trying`'s), for the check
    // against its declared result below.
    auto* const outerTries = std::exchange(m_clauseTries, &body.clauseTries);
    auto* const outerReturns = std::exchange(m_clauseReturns, &body.clauseReturns);
    const auto outerTriesDepth = std::exchange(m_clauseTriesDepth, m_blockDepth);
    // An inline result annotation shares the clause's type parameters: `let wrap(value: A) -> A? =
    // None` relates its result to `value`. The early resolution above uses a separate map for
    // declaration validation; publishing it would turn the result's A into another generic and
    // accept `let n: Integer? = wrap("text")`.
    body.effectiveReturnType = body.contract ? body.contract->result
                               : clause.returnAnnotation
                                   ? resolveTypeExpr(**clause.returnAnnotation, body.genericVars)
                               : definition.inlineReturnType ? definition.inlineReturnType
                                                             : definition.requiredResult;
    // The variables this clause's own annotations write stand for every type while its body is
    // checked.
    const auto outerRigid = m_rigidVars;
    if (!body.contract) {
        for (const auto& [written, variable] : body.genericVars) {
            if (const auto id = typeVariableId(variable);
                id && isInferenceVariable(typeVarFromId(*id)) &&
                !m_currentMakeTargetVars.contains(written)) {
                m_rigidVars.emplace(*id, written);
            }
        }
    }
    // The declared result is what a `match` or `if` ending the body must produce, as a `let`
    // annotation is for its value: each arm fits it, not the first arm's type. Not a result with a
    // letter any type fills, which every arm would fit; one of this clause's own letters fits only
    // itself (`-> A?` for `then x else None`).
    const bool expectsResult =
        body.effectiveReturnType && !anyType(body.effectiveReturnType, [&](const TypePtr& part) {
            const auto id = typeVariableId(resolve(part));
            return id && !m_rigidVars.contains(*id);
        });
    // `A.identity` in the body goes through the clause's own A. So does one its signature line
    // bounds (`total : M is Monad => ...`), which is the placeholder the contract's types hold.
    if (body.contract && clause.signature) {
        for (const auto& [letter, _] : clause.signature->typeParamBounds) {
            const auto boundHere = [&](const TypePtr& type) {
                const auto* bound = std::get_if<ConstrainedType>(&type->kind);
                return bound && bound->varName == letter;
            };
            const auto adopt = [&](const TypePtr& part) {
                const auto* both = std::get_if<IntersectionType>(&part->kind);
                if (!boundHere(part) &&
                    !(both && std::any_of(both->members.begin(), both->members.end(), boundHere))) {
                    return false;
                }
                body.genericVars.try_emplace(letter, part);
                return true;
            };
            if (std::none_of(
                    body.contract->params.begin(), body.contract->params.end(),
                    [&](const TypePtr& param) { return anyType(param, adopt); }) &&
                body.contract->result) {
                anyType(body.contract->result, adopt);
            }
        }
    }
    const auto outerBodyTypeVars = std::exchange(m_bodyTypeVars, body.genericVars);
    // Variables made from here on are the body's own; the parameters' came before, and stay in a
    // joined result (kexhq/kex#1237).
    const int bodyVarMark = m_nextTypeVar;
    const auto bound = bodyBindings();
    body.bodyType = inferBody(clause.body, expectsResult ? body.effectiveReturnType : nullptr);
    m_bodyTypeVars = outerBodyTypeVars;
    // With no declared result, an early `return` answers the call as the last value does: `return
    // false` beside `return Error(…)` made the function a Result, and `filter(~isPrime?)` passed it
    // as a Bool.
    if (!body.effectiveReturnType) {
        body.bodyType = joinedReturns(body.bodyType, clause.body, body.clauseReturns, bodyVarMark);
    }
    // A body ending in one of them gives that variable, not the declared result: `-> Integer = a`
    // for `a: A`, `-> A = b` for `b: B`.
    if (const auto produced = typeVariableId(resolve(body.bodyType));
        produced && m_rigidVars.contains(*produced) && body.effectiveReturnType) {
        const auto declared = resolve(body.effectiveReturnType);
        const auto declaredVar = typeVariableId(declared);
        if ((isConcreteValue(declared) && !containsTypeVariable(declared)) ||
            (declaredVar && *declaredVar != *produced && m_rigidVars.contains(*declaredVar))) {
            error(
                diag::Code::ReturnsRigidTypeVariable, def.location,
                {{"name", def.name},
                 {"expected", typeToString(body.effectiveReturnType)},
                 {"variable", m_rigidVars.at(*produced)}});
        }
    }
    // A clause's `rescue` answers the call as its body would have: each arm's value is the result,
    // and `rescue return x` is one of its `return`s, so both are held to the declared result
    // (kexhq/kex#876).
    if (clause.rescue) {
        checkRescue(
            *clause.rescue, &bound,
            [&](const TypePtr& arm, const ast::Expr& value) {
                if (!body.effectiveReturnType || containsOpenType(body.effectiveReturnType)) {
                    return;
                }
                const auto actual = resolve(arm);
                if (isUndetermined(actual) || std::holds_alternative<NeverType>(actual->kind) ||
                    containsOpenType(actual) || argMatchesParam(actual, body.effectiveReturnType) ||
                    literalCoercesTo(value, body.effectiveReturnType)) {
                    return;
                }
                error(
                    diag::Code::ReturnsOtherTypeHere, value.location,
                    {{"name", def.name},
                     {"expected", typeToString(body.effectiveReturnType)},
                     {"actual", typeToString(actual)}});
            },
            &body.clauseTries);
    }
    // Kept for the check of the body against the declared result below.
    body.clauseRigid = m_rigidVars;
    m_rigidVars = outerRigid;
    m_clauseTries = outerTries;
    m_clauseReturns = outerReturns;
    m_clauseTriesDepth = outerTriesDepth;
    m_inCastSlot = body.previousCastSlot;
    m_currentSlot = body.previousSlot;
    m_currentSlotReplies = body.previousSlotReplies;
}

auto TypeChecker::checkClauseExits(DefinitionCheck& definition, ClauseCheck& body) -> void {
    const auto& def = definition.def;
    const auto& clause = body.clause;
    // Verify body matches declared return type (if declared and concrete). Use argMatchesParam (not
    // typesEqual) to apply the same trait-family relaxations that call-site checking uses — e.g.
    // Int and Integer are compatible, so `add : Int -> Int -> Int` with a body returning Integer
    // (inferred from literal arithmetic) isn't a mismatch. Unless the clause rescues what its
    // `.try`s fail with.
    if (body.effectiveReturnType && !clause.rescue && !clause.isCompileTime) {
        refuseUnheldTries(def.name, body.effectiveReturnType, body.clauseTries);
    }
    // A `return` leaves with its value as the result, so the value must be what the clause
    // declares, as the body's last value must (below). An atom outside the declared set of atoms,
    // as the last value or a `return`'s (kexhq/kex#641).
    if (body.effectiveReturnType && !clause.body.empty()) {
        std::vector<const ast::Expr*> results{clause.body.back().get()};
        for (const auto& [returned, _] : body.clauseReturns) {
            if (returned != results.front()) {
                results.push_back(returned);
            }
        }
        for (const auto* result : results) {
            if (const auto* returned =
                    result ? std::get_if<ast::ReturnExpr>(&result->kind) : nullptr) {
                result = returned->value.get();
            }
            if (const auto* guarded =
                    result ? std::get_if<ast::TrailingIf>(&result->kind) : nullptr) {
                result = guarded->expr.get();
            }
            // `let plane(image) -> Binary = BEAM.wxImage.getAlpha(image)`.
            adoptForeignResult(result, body.effectiveReturnType);
            if (result && literalOutsideSet(*result, body.effectiveReturnType)) {
                typeMismatch(
                    result->location, body.effectiveReturnType,
                    Type::atom(std::get<ast::AtomLiteral>(result->kind).name));
            }
        }
    }
    // Exits a removed form was reported at: the generic mismatch below would only repeat it. The
    // forms a slot used to answer with, each pointed to its replacement: a map of `reply:`, `new:`,
    // `state:` or `stop:` as an exit, and the next state returned where `new` is now assigned.
    if (body.servingHandler && !clause.body.empty()) {
        std::vector<const ast::Expr*> exits{clause.body.back().get()};
        for (const auto& [returned, _] : body.clauseReturns) {
            if (returned != exits.front()) {
                exits.push_back(returned);
            }
        }
        for (const auto* exit : exits) {
            const ast::Expr* value = exit;
            if (const auto* returned = std::get_if<ast::ReturnExpr>(&value->kind)) {
                value = returned->value.get();
            }
            if (const auto* guarded =
                    value ? std::get_if<ast::TrailingIf>(&value->kind) : nullptr) {
                value = guarded->expr.get();
            }
            const auto* map = value ? std::get_if<ast::MapExpr>(&value->kind) : nullptr;
            if (!map) {
                continue;
            }
            std::string keys;
            for (const auto& entry : map->entries) {
                const auto* key =
                    entry.key ? std::get_if<ast::AtomLiteral>(&entry.key->kind) : nullptr;
                if (key && (key->name == "reply" || key->name == "new" || key->name == "state" ||
                            key->name == "stop")) {
                    keys += (keys.empty() ? "" : ", ") + key->name + ":";
                }
            }
            if (!keys.empty()) {
                error(diag::Code::SlotOldAnswer, value->location, {{"keys", keys}});
                body.explainedExits.insert(exit);
            }
        }
        // `slot reset -> Void = New { count: 0 }`: the next state as the value of a slot that
        // answers nothing, which used to install it.
        const auto* last = clause.body.back().get();
        const bool answersNothing =
            def.isAsync || def.hook != ast::ServingHook::None
                ? !body.effectiveReturnType ||
                      typesEqual(resolve(body.effectiveReturnType), Type::voidType())
                : body.effectiveReturnType &&
                      typesEqual(resolve(body.effectiveReturnType), Type::voidType());
        if (answersNothing && m_currentMakeType &&
            !std::holds_alternative<ast::AssignExpr>(last->kind)) {
            const auto typed = m_typeMap.find(last);
            if (typed != m_typeMap.end() &&
                typesEqual(resolve(typed->second), resolve(m_currentMakeType))) {
                std::string written = "New { ... }";
                if (const auto* id = std::get_if<ast::Identifier>(&last->kind)) {
                    written = id->name;
                }
                error(diag::Code::SlotReturnsState, last->location, {{"value", written}});
                body.explainedExits.insert(last);
            }
        }
    }
}

auto TypeChecker::checkClauseReturns(DefinitionCheck& definition, ClauseCheck& body) -> void {
    const auto& def = definition.def;
    const auto& clause = body.clause;
    // `Float` and `Number` are trait bounds, not concrete types, so a result declared as one
    // counted as open, and no `return` from such a function was checked at all: `return "kex"` from
    // `-> Float` passed.
    const auto* numberBound =
        body.effectiveReturnType
            ? std::get_if<ConstrainedType>(&resolve(body.effectiveReturnType)->kind)
            : nullptr;
    const bool primitiveNumberResult = numberBound && primitiveNumberTrait(numberBound->traitName);
    if (body.effectiveReturnType &&
        (!containsOpenType(body.effectiveReturnType) || primitiveNumberResult)) {
        for (const auto& [returned, type] : body.clauseReturns) {
            // A `return x`, or the `x` of a `rescue return x`.
            const auto* asReturn = std::get_if<ast::ReturnExpr>(&returned->kind);
            const auto* value = asReturn ? asReturn->value.get() : returned;
            if (const auto* guarded =
                    value ? std::get_if<ast::TrailingIf>(&value->kind) : nullptr) {
                value = guarded->expr.get();
            }
            if (value) {
                settleLiterals(*value, body.effectiveReturnType);
            }
            const auto actual = resolve(type);
            // An open type can still be judged when no choice for its open parts could make it the
            // declared one: `return Error("bad")` is a `Result<?, String>` whatever its `?`, and
            // never an `Integer`. It went unchecked, and the `Error` came out at the caller as an
            // Integer (kexhq/kex#768).
            const auto declared = resolve(body.effectiveReturnType);
            const bool plainDeclared = std::holds_alternative<PrimitiveType>(declared->kind) ||
                                       std::holds_alternative<SizedIntType>(declared->kind) ||
                                       std::holds_alternative<SizedFloatType>(declared->kind) ||
                                       primitiveNumberResult;
            const auto* actualNamed = std::get_if<NamedType>(&actual->kind);
            const bool shapedActual = std::holds_alternative<OptionalType>(actual->kind) ||
                                      std::holds_alternative<ListType>(actual->kind) ||
                                      std::holds_alternative<TupleType>(actual->kind) ||
                                      std::holds_alternative<MapType>(actual->kind) ||
                                      std::holds_alternative<FuncType>(actual->kind) ||
                                      (actualNamed && actualNamed->name == kex::names::kResultType);
            // A Result is never one of another shape either, whatever its open parts: `return
            // Error(Deferred)` from a `-> Reply<Bool>` slot went unchecked, and BEAM refused the
            // reply the walker took. A trait the declared type names is left to the
            // implementations.
            const auto* declaredNamed = std::get_if<NamedType>(&declared->kind);
            const bool shapedDeclared =
                std::holds_alternative<OptionalType>(declared->kind) ||
                std::holds_alternative<ListType>(declared->kind) ||
                std::holds_alternative<TupleType>(declared->kind) ||
                std::holds_alternative<MapType>(declared->kind) ||
                std::holds_alternative<FuncType>(declared->kind) ||
                (declaredNamed && declaredNamed->name != kex::names::kResultType &&
                 !isTrait(declaredNamed->name));
            const bool resultActual = actualNamed && actualNamed->name == kex::names::kResultType;
            const bool judged = !containsOpenType(actual) || (plainDeclared && shapedActual) ||
                                (resultActual && shapedDeclared);
            if (returned != clause.body.back().get() && judged &&
                !body.explainedExits.contains(returned) &&
                !argMatchesParam(actual, body.effectiveReturnType) &&
                !(value && literalCoercesTo(*value, body.effectiveReturnType))) {
                error(
                    diag::Code::ReturnsOtherTypeHere, returned->location,
                    {{"name", def.name},
                     {"expected", typeToString(body.effectiveReturnType)},
                     {"actual", typeToString(actual)}});
            }
        }
    }
    // So is the result, `let ONE -> Byte = 300`; a `return` there is one of the returns above.
    if (body.effectiveReturnType && !clause.body.empty() && clause.body.back() &&
        !std::holds_alternative<ast::ReturnExpr>(clause.body.back()->kind)) {
        settleLiterals(*clause.body.back(), body.effectiveReturnType);
    }
}

auto TypeChecker::checkClauseResult(DefinitionCheck& definition, ClauseCheck& body) -> void {
    const auto& def = definition.def;
    const auto& clause = body.clause;
    // The clause's own letters are still one fixed type while its result is checked: `-> [X]` takes
    // no `["s"]` (kexhq/kex#1235). Restored above, they let any element fit a letter inside a list
    // or an optional.
    const auto outsideRigid = std::exchange(m_rigidVars, body.clauseRigid);
    if (body.effectiveReturnType && isVoidType(resolve(body.effectiveReturnType)) &&
        !clause.body.empty() && clause.body.back()) {
        settleVoidResult(*clause.body.back());
    }
    if (body.effectiveReturnType &&
        !std::holds_alternative<TypeVar>(body.effectiveReturnType->kind) &&
        !std::holds_alternative<UnknownType>(body.effectiveReturnType->kind) &&
        !deferIfPending(body.bodyType, body.effectiveReturnType, def.location) &&
        !std::holds_alternative<UnknownType>(body.bodyType->kind) &&
        !std::holds_alternative<TypeVar>(body.bodyType->kind) &&
        !argMatchesParam(body.bodyType, body.effectiveReturnType) &&
        !(!clause.body.empty() && body.explainedExits.contains(clause.body.back().get())) &&
        // `foul first() -> BookId = 1`: a literal result enters the distinct type it is declared to
        // return.
        ![&] {
            if (clause.body.empty() || !clause.body.back()) {
                return false;
            }
            const ast::Expr* result = clause.body.back().get();
            if (const auto* returned = std::get_if<ast::ReturnExpr>(&result->kind)) {
                result = returned->value.get();
            }
            return result && literalCoercesTo(*result, body.effectiveReturnType);
        }()) {
        const bool required = body.effectiveReturnType == definition.requiredResult;
        // The result that answers the wrong type, underlined against the return type it breaks,
        // when that result is the one at fault: an early `return` of another type leaves it on the
        // declaration.
        const ast::Expr* result = resultExpressionOf(clause);
        const bool resultAtFault = !required && clause.returnAnnotation && result && [&] {
            const auto typed = m_typeMap.find(result);
            return typed != m_typeMap.end() &&
                   typesEqual(resolve(typed->second), resolve(body.bodyType));
        }();
        if (resultAtFault && hasNoValue(result)) {
            error(diag::Code::IfWithoutElseHasNoValue, result->location);
            labelLast(
                "this has no value when the condition is false",
                (*clause.returnAnnotation)->location, "a value is expected because of this");
        } else {
            error(
                required ? diag::Code::RequiredReturnTypeMismatch
                         : diag::Code::DeclaredReturnTypeMismatch,
                resultAtFault ? result->location : def.location,
                {{"name", def.name},
                 {"expected", typeToString(body.effectiveReturnType)},
                 {"actual", typeToString(body.bodyType)}});
            if (resultAtFault) {
                labelLast(
                    "this has type " + typeToString(body.bodyType),
                    (*clause.returnAnnotation)->location, "expected because of this return type");
            }
        }
    }
    m_rigidVars = outsideRigid;
    // `let half -> Float = 1`: the declared result is final, and takes an integer literal as a
    // float (decision 2).
    if (body.effectiveReturnType) {
        if (const ast::Expr* result = resultExpressionOf(clause)) {
            settleLiterals(*result, body.effectiveReturnType);
        }
    }
    // What the body leaves open is the written return type's, as a `let` annotation's
    // (declaredBindingType): `let wrapped() -> Integer? = pure(7)` makes that call's `M` an
    // Optional.
    if (body.effectiveReturnType && clause.returnAnnotation &&
        isFullyConcrete(resolve(body.effectiveReturnType)) && containsTypeVariable(body.bodyType)) {
        unify(body.bodyType, body.effectiveReturnType, /*bindRight=*/false);
    }
    // A result written as a type variable promises any type the caller asks for: a body that
    // answers one concrete type, which the variable never became, breaks it (`let same(a: A) -> A =
    // 1`, kexhq/kex#644). The variable is still free after the body only where nothing in it tied
    // the variable to a type. Written on the function itself: a trait's contract names its
    // implementer's type.
    const auto declaredResult =
        body.effectiveReturnType ? resolve(body.effectiveReturnType) : nullptr;
    if (!body.contract && clause.returnAnnotation && declaredResult &&
        isUndetermined(declaredResult) && containsTypeVariable(declaredResult)) {
        const auto produced = resolve(body.bodyType);
        if (isConcreteValue(produced)) {
            error(
                diag::Code::DeclaredReturnTypeMismatch, def.location,
                {{"name", def.name},
                 {"expected", typeToString(body.effectiveReturnType)},
                 {"actual", typeToString(produced)}});
        }
    }
    // A declared `-> Number` tied to the parameter that is a `Number` (decision 4) promises the
    // caller's own number type: a body that answers one concrete type (`scale : Number -> Number`
    // with `x * 2.5`, a Float) would type `scale(3)` as an Integer that is 7.5.
    if (!body.contract && declaredResult) {
        const auto* tied = std::get_if<ConstrainedType>(&declaredResult->kind);
        const auto produced = resolve(body.bodyType);
        if (tied && tied->genericId < 0 && isConcreteValue(produced)) {
            error(
                diag::Code::DeclaredReturnTypeMismatch, def.location,
                {{"name", def.name},
                 {"expected", typeToString(body.effectiveReturnType)},
                 {"actual", typeToString(produced)}});
        }
    }
}

auto TypeChecker::recordClause(DefinitionCheck& definition, ClauseCheck& body) -> void {
    const auto& def = definition.def;
    const auto& clause = body.clause;
    // Resolve TypeVars — body inference may have constrained unannotated params via unifyVar (e.g.
    // `n * 2` → n : Number).
    for (auto& pt : body.paramTypes) {
        pt = resolve(pt);
    }
    if (body.index == 0) {
        m_clauseParamTypes[&def] = body.paramTypes;
    }
    popScope();
    // Prefer the declared/annotated return type for annotated functions — using the inferred body
    // type would expose internal TypeVars to call sites, which can be incorrectly constrained by
    // the first call.
    auto concrete = [](const TypePtr& t) { return !std::holds_alternative<TypeVar>(t->kind); };
    // A written letter (`-> A`) over a body whose type is not known is the contract still: Map's
    // `reduce` answers its accumulator's A.
    auto resultType = (body.effectiveReturnType &&
                       (concrete(body.effectiveReturnType) ||
                        std::holds_alternative<UnknownType>(resolve(body.bodyType)->kind)))
                          ? body.effectiveReturnType
                          : resolve(body.bodyType);
    if (!body.effectiveReturnType && !clause.rescue && !body.clauseTries.empty() &&
        !clause.body.empty()) {
        const auto outer = std::exchange(m_rigidVars, body.clauseRigid);
        resultType = inferredFailingResult(
            def.name, clause.body, body.clauseTries, resultType,
            clause.isCompileTime ? BodyKind::Constant : BodyKind::Function);
        m_rigidVars = outer;
    }
    m_clauseTypes[&clause] = {
        body.paramTypes, body.effectiveReturnType || !clause.rescue ? resultType : nullptr};
    // Trailing parameters with a default are optional at the call site.
    std::size_t required = clause.params.size();
    while (required > 0 && clause.params[required - 1].defaultValue) {
        required--;
    }
    Signature checkedSignature{
        def.name, std::move(body.paramTypes), resultType, def.isFoul, required};
    // Kept so a call site can place NAMED arguments into this function's parameter slots. Only a
    // FunctionDef knows the names; a `:>` annotation does not spell them.
    for (const auto& param : clause.params) {
        checkedSignature.paramNames.push_back(param.name ? *param.name : "");
    }
    checkedSignature.clause = &clause;
    checkedSignature.declaredAt = declarationSite(def, clause);
    // The pre-pass's result variable for this clause gets the body's answer, before generalizing
    // renames the clause's own variables.
    if (auto pending = m_pendingResults.find(&clause); pending != m_pendingResults.end()) {
        const int id = pending->second;
        m_pendingResults.erase(pending);
        answerPending(id, resultType);
    }
    // And each implementing type's copy of a trait default, `This` its own.
    for (auto [inherited, end] = m_inheritedPendingResults.equal_range(&clause); inherited != end;
         ++inherited) {
        answerPending(inherited->second.second, bindThis(resultType, inherited->second.first));
    }
    m_inheritedPendingResults.erase(&clause);
    // `let id(x) = x` is polymorphic, and every call site must get its own instance of it rather
    // than all of them sharing one variable.
    generalizeSignature(checkedSignature, body.typeVarMark, body.bodyType);
    definition.signatures.push_back(std::move(checkedSignature));
}

} // namespace kex::semantic
