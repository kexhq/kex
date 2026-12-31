// Checking a function's definition (TypeChecker::checkFunctionDef): its contract, and what it publishes.
#include "ast/pattern_names.hxx"
#include "../ast/function_groups.hxx"
#include "../common/signature_params.hxx"
#include "../ast/type_text.hxx"
#include "../ast/clone.hxx"
#include "../ast/walk.hxx"
#include "../common/mangle.hxx"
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

auto TypeChecker::checkFunctionDef(const ast::FunctionDef& def) -> void {
    checkDefinitionShape(def);
    noteClauseCoverage(def);
    for (const auto& clause : def.clauses) {
        m_definitionOfClause.emplace(&clause, &def);
    }
    // A function of a `make` for a trait takes its receiver's dictionary.
    if (m_currentMakeType) {
        if (auto trait = declaredTraitOf(m_currentMakeType); !trait.empty()) {
            m_makeTargetTraits[&def] = std::move(trait);
        }
    }
    auto savedDeclarationImports = m_declarationImports;
    if (auto imports = m_functionImports.find(&def); imports != m_functionImports.end()) {
        m_declarationImports = imports->second;
    }
    DefinitionCheck definition{def};
    checkDefinitionHeader(definition);
    findContract(definition);
    findRequirement(definition);
    findClauseContracts(definition);
    for (std::size_t ci = 0; ci < def.clauses.size(); ci++) {
        checkClause(definition, ci);
    }
    compareClauseResults(definition);
    if (!m_inMakeBlock) {
        for (auto& signature : definition.signatures) {
            signature.declaringModule = m_currentModulePath;
        }
    }
    registerMakeFunction(definition);
    if (!m_inMakeBlock) {
        publishFreeFunction(definition);
    }
    m_declarationImports = std::move(savedDeclarationImports);
}

auto TypeChecker::checkDefinitionShape(const ast::FunctionDef& def) -> void {
    for (const auto& clause : def.clauses) {
        std::vector<std::pair<std::string, SourceLocation>> names;
        for (const auto& param : clause.params) {
            if (param.pattern && *param.pattern) {
                std::vector<std::string> bound;
                ast::collectPatternNames(**param.pattern, bound);
                for (auto& name : bound) {
                    names.emplace_back(std::move(name), (*param.pattern)->location);
                }
            } else if (param.name) {
                names.emplace_back(*param.name, param.location);
            }
        }
        refuseRepeatedParameters(names);
    }
    // A server's `starting` and `stopping` hooks: not messages, so they have no result; `starting`
    // takes nothing, `stopping` nothing or the StopCause.
    if (def.hook != ast::ServingHook::None) {
        const bool stopping = def.hook == ast::ServingHook::Stopping;
        for (const auto& clause : def.clauses) {
            if (clause.returnAnnotation && *clause.returnAnnotation) {
                error(
                    diag::Code::ServingHookResult, (*clause.returnAnnotation)->location,
                    {{"name", def.name}});
            }
            const bool causeOnly =
                stopping && clause.params.size() == 1 &&
                (!clause.params.front().type || !*clause.params.front().type ||
                 ast::typeText(**clause.params.front().type) == kex::names::kStopCauseType);
            if (!clause.params.empty() && !causeOnly) {
                error(
                    stopping ? diag::Code::StoppingHookParameters
                             : diag::Code::StartingHookParameters,
                    def.location);
            }
        }
    }
}

auto TypeChecker::checkDefinitionHeader(DefinitionCheck& definition) -> void {
    const auto& def = definition.def;
    // Purity is scoped to the RECEIVER as well as the module: two types'
    // functions are not overloads of each other, so `FileHandle`'s pure `read`
    // and a `make Mock.Files` block's `foul read` are unrelated definitions
    // that merely share a name (kexhq/kex#143).
    //
    // `declarationKey` stays module-scoped: it looks up standalone
    // annotations, which are declared at module level and matched by name.
    definition.declarationKey = m_currentModulePath + "\n" + def.name;
    const auto purityKey =
        m_currentModulePath + "\n" +
        (m_inMakeBlock && m_currentMakeType ? typeToString(m_currentMakeType) + "."
                                            : std::string()) +
        def.name;
    if (auto [purity, inserted] = m_overloadPurity.emplace(purityKey, def.isFoul);
        !inserted && purity->second != def.isFoul) {
        auto location = def.location;
        if (def.isFoul) {
            location.column += 5; // point after `foul `, at the function name
        }
        error(diag::Code::OverloadPurityMismatch, location, {{"name", def.name}});
    }
    // The rule lowering's arity follows (ast::takesReceiverPattern): a literal first parameter
    // (`repeat(0)`) is an argument, not the receiver.
    definition.receiverIsFirstParam =
        m_inMakeBlock && !def.clauses.empty() && ast::takesReceiverPattern(def.clauses[0]);
    // A "declared" signature is one from a standalone TypeAnnotation (`fact : Integer -> Integer`)
    // — tracked in m_annotationDeclared. Pre-registered provisional sigs (for
    // forward-reference/recursion) are in m_userSignatures but NOT in m_annotationDeclared, so they
    // don't affect param-type selection or return-type verification here.
    definition.scopedDeclared = m_scopedDeclaredSignatures.find(definition.declarationKey);
    // A function another unit reaches through the module's interface is annotated (decision 1, §14
    // item 5): KexI carries its signature, not its body. Only a module in a file other than the
    // entry's is one. A function the compiler generated (`__kexTemplate_…`) has no source to
    // annotate.
    if (!def.name.starts_with("__") && !m_inMakeBlock && !m_currentModulePath.empty() &&
        !def.isSlot && !def.clauses.empty() &&
        (def.clauses.front().hasParamList || !def.clauses.front().params.empty()) &&
        definition.scopedDeclared == m_scopedDeclaredSignatures.end() &&
        !m_privateFreeFunctions.contains(definition.declarationKey) &&
        (m_inFileModule ||
         (!m_entryFiles.empty() &&
          std::find(m_entryFiles.begin(), m_entryFiles.end(), std::string(def.location.file)) ==
              m_entryFiles.end()))) {
        std::string what;
        for (const auto& clause : def.clauses) {
            for (const auto& param : clause.params) {
                if (param.name && !param.pattern && !param.type && !param.signatureType) {
                    what = "its parameter `" + *param.name + "`";
                    break;
                }
            }
            if (what.empty() && !clause.returnAnnotation) {
                what = "its result";
            }
            if (!what.empty()) {
                break;
            }
        }
        if (!what.empty()) {
            error(
                diag::Code::ExportedFunctionUnannotated, def.location,
                {{"name", def.name}, {"module", m_currentModulePath}, {"what", what}});
        }
    }
}

auto TypeChecker::definedWithArity(const ast::FunctionDef& def, std::size_t arity) const -> bool {
    for (const auto& key :
         {def.name, m_currentModulePath.empty()
                        ? def.name
                        : kex::mangle::qualify(m_currentModulePath, def.name)}) {
        if (const auto found = m_userSignatures.find(key); found != m_userSignatures.end()) {
            for (const auto& signature : found->second) {
                if (signature.clause && signature.params.size() == arity) {
                    return true;
                }
            }
        }
    }
    return false;
}

// Whether `receiver` is the type whose `make` block is being checked.
auto TypeChecker::isMakeTarget(const TypePtr& receiver) -> bool {
    const auto mine = resolve(m_currentMakeType);
    const auto theirs = resolve(receiver);
    const auto* mineNamed = std::get_if<NamedType>(&mine->kind);
    const auto* theirsNamed = std::get_if<NamedType>(&theirs->kind);
    if (mine->kind.index() != theirs->kind.index()) {
        return false;
    }
    return !mineNamed || mineNamed->name == theirsNamed->name;
}

auto TypeChecker::findContract(DefinitionCheck& definition) -> void {
    const auto& def = definition.def;
    // `declarationKey` is module-scoped only, not receiver-scoped — a standalone annotation for a
    // free fn (or another make block's function) sharing this name would otherwise claim a make
    // function that has no relation to it at all, e.g. a free `tag : String -> String` leaking onto
    // `make String`'s own `tag` and tripping a spurious arity-mismatch warning downstream (#105). A
    // make-block function's contract comes only from its own receiver-matched signature (below,
    // `makeDeclared`), never from this module-scoped, receiver-blind lookup.
    definition.declared = [&]() -> const Signature* {
        if (m_inMakeBlock) {
            return nullptr;
        }
        if (definition.scopedDeclared == m_scopedDeclaredSignatures.end()) {
            return nullptr;
        }
        // A lone declaration is still the contract even when its arity is wrong; checkFunctionDef
        // then emits the established annotation/body diagnostics instead of silently treating it as
        // unrelated.
        if (definition.scopedDeclared->second.size() == 1) {
            return &definition.scopedDeclared->second.front();
        }
        const auto arity = def.clauses.empty() ? size_t(0) : def.clauses.front().params.size();
        const Signature* match = nullptr;
        for (const auto& signature : definition.scopedDeclared->second) {
            if (signature.params.size() != arity) {
                continue;
            }
            // Several same-arity contracts describe a runtime overload set implemented by one
            // permissive body (for example FS.File.open by mode). No single contract may type that
            // body; preserve all call-site signatures without choosing one arbitrarily.
            if (match) {
                return nullptr;
            }
            match = &signature;
        }
        return match;
    }();
    if (definition.declared && !definition.declared->params.empty() && !def.clauses.empty() &&
        !def.clauses.front().hasParamList && def.clauses.front().params.empty() &&
        !definedWithArity(def, definition.declared->params.size())) {
        definition.valueContract = *definition.declared;
        definition.valueContract->result =
            Type::func(definition.valueContract->params, definition.valueContract->result);
        definition.valueContract->params.clear();
        definition.valueContract->requiredParams.reset();
        definition.declared = &*definition.valueContract;
    }
    // `(Integer, Integer) -> Integer` is a function of one tuple. Over a definition of two
    // parameters it almost certainly meant two, and applied anyway it typed `a` as the tuple and
    // invented a `B`, so the body and every right call were errors (kexhq/kex#785). Said once, and
    // not applied: the definition is checked, and called, as written.
    if (definition.declared && definition.declared->params.size() == 1 && !def.clauses.empty()) {
        const auto arity = def.clauses.front().params.size();
        const auto* tuple =
            std::get_if<TupleType>(&resolve(definition.declared->params.front())->kind);
        if (tuple && arity > 1 && tuple->elements.size() == arity) {
            std::string curried;
            for (const auto& element : tuple->elements) {
                curried += typeToString(element) + " -> ";
            }
            curried += typeToString(definition.declared->result);
            error(
                diag::Code::AnnotationTupleForParameters, def.location,
                {{"name", def.name},
                 {"tuple", typeToString(definition.declared->params.front())},
                 {"count", std::to_string(arity)},
                 {"curried", curried}});
            const auto wrong = *definition.declared;
            definition.declared = nullptr;
            const auto isWrong = [&](const Signature& signature) {
                return !signature.clause && signature.params.size() == 1 &&
                       typesEqual(signature.params.front(), wrong.params.front());
            };
            for (const auto& key :
                 {def.name, m_currentModulePath.empty()
                                ? def.name
                                : kex::mangle::qualify(m_currentModulePath, def.name)}) {
                if (const auto found = m_userSignatures.find(key);
                    found != m_userSignatures.end()) {
                    std::erase_if(found->second, isWrong);
                }
            }
            m_scopedDeclaredSignatures.erase(definition.declarationKey);
            definition.scopedDeclared = m_scopedDeclaredSignatures.end();
            m_annotationDeclared.erase(def.name);
        }
    }

    // A `:>` declaration inside `make` is the function's contract just as a standalone annotation
    // is for a top-level function. The registered receiver signature includes `this`; FunctionDef
    // clauses do not, so use a receiver-less copy while checking their parameters and return
    // bodies. Without this, clause-style implementations were inferred from scratch: a generic
    // callback parameter could collapse to Void and poison calls in a later function even though
    // the declared interface returned `[X]`. A contract belongs to the type whose `make` declares
    // it. `argMatchesParam` alone is not enough: any value passes as an Optional, so `Rational`'s
    // `to` would take Optional's `to :> Type<T> -> T?` as its own.
    const auto isOwnReceiver = [&](const TypePtr& receiver) {
        return argMatchesParam(m_currentMakeType, receiver) && isMakeTarget(receiver);
    };
    if (!definition.declared && m_inMakeBlock && m_currentMakeType &&
        m_annotatedFunctions.count(def.name)) {
        if (auto functions = m_receiverSignatures.find(def.name);
            functions != m_receiverSignatures.end()) {
            const auto arity = def.clauses.empty() ? size_t(0) : def.clauses.front().params.size();
            const auto receiverOffset = definition.receiverIsFirstParam ? 0u : 1u;
            for (const auto& signature : functions->second) {
                if (signature.makeModule != m_currentMakeModule ||
                    signature.params.size() != arity + receiverOffset ||
                    !isOwnReceiver(signature.params.front())) {
                    continue;
                }
                if (definition.makeDeclared) {
                    definition.makeDeclared.reset();
                    break;
                }
                definition.makeDeclared = signature;
                if (!definition.receiverIsFirstParam) {
                    definition.makeDeclared->params.erase(definition.makeDeclared->params.begin());
                }
            }
        }
        // A definition no declaration of this type has the arity of is an overload of its own, when
        // the declared one is defined as well. Otherwise it is the declared function written
        // wrongly: held to that declaration, as a free function is, so `let ship(Paid(_), id)`
        // under `ship :> String -> Reply` matches a String (kexhq/kex#1362).
        const auto written =
            def.clauses.empty() ? size_t(0) : ast::makeFunctionArity(def.clauses.front()) - 1;
        const bool isValue = !def.clauses.empty() && !def.clauses.front().hasParamList &&
                             def.clauses.front().params.empty();
        if (!def.isSlot && def.hook == ast::ServingHook::None && !isValue && !def.clauses.empty() &&
            !isStandardLibrarySource(def.location.file) &&
            !hasAnnotatedSignatureForReceiver(
                def.name, m_currentMakeType, written, m_currentMakeModule)) {
            const auto defined = m_definedReceiverKeys.find(def.name);
            const Signature* unmet = nullptr;
            bool several = false;
            if (auto functions = m_receiverSignatures.find(def.name);
                functions != m_receiverSignatures.end()) {
                for (const auto& signature : functions->second) {
                    if (signature.params.empty() || signature.clause ||
                        signature.makeModule != m_currentMakeModule ||
                        !isOwnReceiver(signature.params.front())) {
                        continue;
                    }
                    const auto takes = signature.params.size() - 1;
                    if (!hasAnnotatedSignatureForReceiver(
                            def.name, m_currentMakeType, takes, m_currentMakeModule) ||
                        (defined != m_definedReceiverKeys.end() &&
                         defined->second.contains(
                             {m_currentMakeModule,
                              annotatedReceiverKey(m_currentMakeType, takes)})) ||
                        std::ranges::any_of(functions->second, [&](const Signature& other) {
                            return other.clause && other.makeModule == m_currentMakeModule &&
                                   other.params.size() == signature.params.size() &&
                                   isOwnReceiver(other.params.front());
                        })) {
                        continue;
                    }
                    several = unmet != nullptr;
                    unmet = &signature;
                }
            }
            if (unmet && !several) {
                error(diag::Code::MakeSignatureUndefined, def.location, {{"name", def.name}});
                definition.makeDeclared = *unmet;
                if (!definition.receiverIsFirstParam) {
                    definition.makeDeclared->params.erase(definition.makeDeclared->params.begin());
                }
            }
        }
        if (definition.makeDeclared) {
            definition.declared = &*definition.makeDeclared;
        }
    }
    definition.hasDeclaredContracts =
        definition.scopedDeclared != m_scopedDeclaredSignatures.end() ||
        definition.makeDeclared.has_value();
}

auto TypeChecker::findRequirement(DefinitionCheck& definition) -> void {
    const auto& def = definition.def;
    // Resolve inline return type annotation (-> Type on the function def line), present when no
    // separate TypeAnnotation declaration exists.
    if (!def.clauses.empty() && def.clauses[0].returnAnnotation) {
        auto gvars = m_currentMakeTargetVars;
        definition.inlineReturnType = resolveTypeExpr(**def.clauses[0].returnAnnotation, gvars);
        if (definition.declared && !containsOpenType(definition.declared->result) &&
            !containsOpenType(definition.inlineReturnType) &&
            !typesEqual(
                resolve(definition.declared->result), resolve(definition.inlineReturnType))) {
            error(
                diag::Code::InlineReturnTypeDisagrees, (*def.clauses[0].returnAnnotation)->location,
                {{"name", def.name},
                 {"inline", typeToString(resolve(definition.inlineReturnType))},
                 {"declared", typeToString(resolve(definition.declared->result))}});
        }
    }

    // A member that declares no result answers to the result a trait its type claims requires of
    // it: `foul getChar = "c"` implementing IO's `getChar :> String?` was accepted, and failed at
    // its caller's first `.or` (found by `make fuzz-metamorphic`). A result bounded by a trait
    // binds too: `area :> Float` takes any Float, never a String (kexhq/kex#642). Its parameters,
    // where they are annotated, must take what the requirement passes them. Of same-arity overloads
    // (`take(text: String)` beside `take(count: Integer)`), the one this clause's annotations take
    // answers it: held to the first, the Integer overload was "required to take String"
    // (kexhq/kex#623). A clause written with its receiver as a pattern (`let kind(@Kilo(unit))`)
    // answers a requirement with the parameters after it.
    if (!definition.declared && m_inMakeBlock && m_currentMakeType && !def.clauses.empty()) {
        const auto& params = def.clauses.front().params;
        definition.requirementOffset =
            !params.empty() && params.front().pattern && *params.front().pattern &&
                    std::holds_alternative<ast::ThisPattern>((*params.front().pattern)->kind)
                ? 1
                : 0;
        auto genericVars = m_currentMakeTargetVars;
        auto answers = [&](const Signature& required) {
            for (size_t pi = definition.requirementOffset; pi < params.size(); ++pi) {
                if (params[pi].type &&
                    !argMatchesParam(
                        resolve(bindThis(
                            required.params[pi - definition.requirementOffset], m_currentMakeType)),
                        resolveTypeExpr(**params[pi].type, genericVars))) {
                    return false;
                }
            }
            return true;
        };
        for (const auto* required : m_traits.requiredOverloads(m_currentMakeType, def.name)) {
            // A requirement over a constructor (`into : F<A> -> (A -> F<B>) -> F<B>`) writes its
            // receiver: at this type, and without it, it types the parameters an implementation
            // writes (`let into(f)`).
            if (const auto applied = constructorRequirementAt(*required, m_currentMakeType)) {
                definition.ownedRequirements.push_back(*applied);
                required = &definition.ownedRequirements.back();
            }
            if (required->params.size() + definition.requirementOffset == params.size() &&
                (!definition.requirement ||
                 (!answers(*definition.requirement) && answers(*required)))) {
                definition.requirement = required;
            }
        }
        // An overload beside the one implementing the requirement is the type's own: Complex's
        // `+(other: Number)`, in another `make` block than the `+(other: Complex)` that Numeric
        // requires, is held to nothing (kexhq/kex#894).
        if (definition.requirement && !answers(*definition.requirement)) {
            const auto implemented = [&](const Signature& signature) {
                if (signature.params.size() != definition.requirement->params.size() + 1 ||
                    !typesEqual(resolve(signature.params.front()), resolve(m_currentMakeType))) {
                    return false;
                }
                for (std::size_t i = 0; i < definition.requirement->params.size(); ++i) {
                    if (!argMatchesParam(
                            resolve(bindThis(definition.requirement->params[i], m_currentMakeType)),
                            resolve(signature.params[i + 1]))) {
                        return false;
                    }
                }
                return true;
            };
            if (const auto own = m_receiverSignatures.find(def.name);
                own != m_receiverSignatures.end() &&
                std::any_of(own->second.begin(), own->second.end(), implemented)) {
                definition.requirement = nullptr;
            }
        }
    }
    // A result the implementation writes is still the requirement's: `let area -> String` where the
    // trait requires `area :> Float` was accepted, the annotation overriding the requirement, and a
    // caller holding a `Shape` got a String (the plan's §11, item 2; #642).
    if (definition.requirement && definition.requirement->result && definition.inlineReturnType) {
        const auto wanted = resolve(bindThis(definition.requirement->result, m_currentMakeType));
        const auto written = resolve(definition.inlineReturnType);
        if (wanted && isConcreteOrBound(wanted) && !typesEqual(wanted, Type::voidType()) &&
            !isUndetermined(written) && !argMatchesParam(written, wanted)) {
            error(
                diag::Code::RequiredDeclaredReturn, (*def.clauses[0].returnAnnotation)->location,
                {{"name", def.name},
                 {"expected", typeToString(wanted)},
                 {"actual", typeToString(written)}});
        }
    }
    if (definition.requirement && !definition.inlineReturnType) {
        // Letters included: `bind(address, block)` implementing `bind : String -> (TCPListener ->
        // A) -> Result<A, NetError>` answers the `A` its block does, the parameters having taken
        // the requirement's letters too.
        if (auto result = bindThis(definition.requirement->result, m_currentMakeType);
            result && !typesEqual(resolve(result), Type::voidType()) &&
            !std::holds_alternative<UnknownType>(resolve(result)->kind) &&
            (isConcreteOrBound(resolve(result)) || containsTypeVariable(resolve(result)))) {
            definition.requiredResult = std::move(result);
        }
    }

    definition.returnType = definition.declared           ? definition.declared->result
                            : definition.inlineReturnType ? definition.inlineReturnType
                                                          : freshTypeVar();
}

auto TypeChecker::findClauseContracts(DefinitionCheck& definition) -> void {
    const auto& def = definition.def;
    // The function name is deliberately NOT bound as a variable here. It used to be defined as its
    // own RETURN type, which made a function that returns a function indistinguishable from that
    // returned function: the call-resolution path below looks a name up as a local FuncType binding
    // before consulting registered signatures, so `foul mk() -> (String -> String)` resolved `mk()`
    // against the CLOSURE's arity and reported "`mk` expects 1 argument(s), got 0" (kexhq/kex#288).
    // Calls resolve through m_functionSignatures, so nothing needs the binding.

    // A concrete annotation on one clause is the public parameter contract for sibling pattern
    // clauses too (`factorial(0)` beside `factorial(n: Int)`). A literal by itself is only a match
    // condition, however: numeric patterns deliberately match across the Integer/Float tower, so
    // `classify(0)` beside an unannotated catch-all must not narrow the whole function to Integer.
    for (const auto& clause : def.clauses) {
        if (definition.siblingParamContracts.size() < clause.params.size()) {
            definition.siblingParamContracts.resize(clause.params.size());
        }
        auto clauseGenerics = m_currentMakeTargetVars;
        for (size_t pi = 0; pi < clause.params.size(); ++pi) {
            if (!definition.siblingParamContracts[pi] && clause.params[pi].type) {
                definition.siblingParamContracts[pi] =
                    resolveTypeExpr(**clause.params[pi].type, clauseGenerics);
            }
        }
    }
    if (auto provisional = m_userSignatures.find(def.name); provisional != m_userSignatures.end()) {
        for (const auto& signature : provisional->second) {
            if (signature.params.size() != definition.siblingParamContracts.size()) {
                continue;
            }
            for (size_t pi = 0; pi < signature.params.size(); ++pi) {
                if (!definition.siblingParamContracts[pi] &&
                    std::any_of(
                        def.clauses.begin(), def.clauses.end(),
                        [&](const auto& clause) {
                            return pi < clause.params.size() && clause.params[pi].pattern &&
                                   std::holds_alternative<ast::LiteralPattern>(
                                       (*clause.params[pi].pattern)->kind);
                        }) &&
                    !std::holds_alternative<TypeVar>(signature.params[pi]->kind) &&
                    !std::holds_alternative<UnknownType>(signature.params[pi]->kind)) {
                    definition.siblingParamContracts[pi] = signature.params[pi];
                }
            }
        }
    }

    // An overload set folded into one definition, a contract written above each clause (`speak :
    // Cat -> String` over `let speak(c)`, then `speak : Dog -> String` over `let speak(d)`): clause
    // i implements the i-th, both in source order. Several contracts over ONE clause are one
    // permissive body's (`FS.File.open` by mode), so the counts must agree.
    if (!definition.declared && !m_inMakeBlock && def.clauses.size() > 1 &&
        definition.scopedDeclared != m_scopedDeclaredSignatures.end()) {
        const auto arity = def.clauses.front().params.size();
        for (const auto& signature : definition.scopedDeclared->second) {
            if (signature.params.size() == arity) {
                definition.clauseContracts.push_back(&signature);
            }
        }
        const bool oneArity =
            std::all_of(def.clauses.begin(), def.clauses.end(), [&](const auto& clause) {
                return clause.params.size() == arity;
            });
        if (!oneArity || definition.clauseContracts.size() != def.clauses.size()) {
            definition.clauseContracts.clear();
        }
    }

    // One body is one overload; in a `make` block it may have rivals.
    definition.written = def.clauses.size() > 1 || m_inMakeBlock
                             ? declaredParameterTypes(def, definition.clauseContracts)
                             : std::vector<std::vector<TypePtr>>{};
    decideOverloads(def, definition.written);
    if (m_inMakeBlock) {
        m_makeFunctionTypes.emplace_back(&def, definition.written);
    }
    checkClauseDefaults(def, definition.written);
}

auto TypeChecker::compareClauseResults(DefinitionCheck& definition) -> void {
    const auto& def = definition.def;
    // Clauses one call can reach must answer one type. Each clause is its own signature, and a call
    // takes the first whose parameters accept it, so `let g(0) = (1, 2)` beside `let g(_) = (1, 2,
    // 3)` typed `g(1)` as a pair: `let (p, q) = g(1)` checked clean and BEAM failed the match.
    // Clauses that take different types (`to(String)` beside `to(Float)`) are overloads and answer
    // what they like; generic letters match anything here, so only a real conflict between two
    // concrete shapes is reported.
    if (!definition.declared && definition.clauseContracts.empty() &&
        definition.signatures.size() > 1) {
        for (std::size_t later = 1; later < definition.signatures.size(); ++later) {
            const auto& clause = def.clauses[later];
            for (std::size_t earlier = 0; earlier < later; ++earlier) {
                auto& first = definition.signatures[earlier];
                auto& second = definition.signatures[later];
                if (first.params.size() != second.params.size() || !first.result ||
                    !second.result) {
                    continue;
                }
                std::vector<int> journal;
                auto* const outer = std::exchange(m_substJournal, &journal);
                bool overlap = true;
                for (std::size_t pi = 0; overlap && pi < first.params.size(); ++pi) {
                    overlap = unify(first.params[pi], second.params[pi]);
                }
                const bool disagree = overlap && !unify(first.result, second.result);
                m_substJournal = outer;
                for (const int id : journal) {
                    m_subst.erase(id);
                }
                // `Green` and `Blue`: a call answers their type.
                if (const auto joined =
                        disagree ? siblingConstructorJoin(first.result, second.result) : nullptr) {
                    first.result = joined;
                    second.result = joined;
                    continue;
                }
                if (disagree) {
                    error(
                        diag::Code::ClauseResultsDisagree,
                        clause.body.empty() ? def.location : clause.body.back()->location,
                        {{"name", def.name},
                         {"clause", std::to_string(later + 1)},
                         {"earlier", std::to_string(earlier + 1)},
                         {"type", typeToString(resolve(second.result))},
                         {"other", typeToString(resolve(first.result))}});
                    break;
                }
            }
        }
    }
}

auto TypeChecker::registerMakeFunction(DefinitionCheck& definition) -> void {
    const auto& def = definition.def;
    // Preserve the checked declaration interface before the signatures are moved into the
    // unqualified call-resolution table below.
    m_functionSignatures[&def] = definition.signatures;

    // `:>` signatures are registered before bodies are checked, so defaults are not known yet. Copy
    // the checked required arity back now. UFCS counts an implicit receiver as an argument; an
    // explicit @/range receiver pattern already occupies that slot in the clause.
    if (m_inMakeBlock && m_currentMakeType && m_annotatedFunctions.count(def.name)) {
        auto functions = m_receiverSignatures.find(def.name);
        if (functions != m_receiverSignatures.end()) {
            for (auto& function : functions->second) {
                if (function.makeModule != m_currentMakeModule || function.params.empty() ||
                    !isMakeTarget(function.params.front())) {
                    continue;
                }
                for (const auto& checked : definition.signatures) {
                    const auto receiverOffset = definition.receiverIsFirstParam ? 0u : 1u;
                    if (function.params.size() != checked.params.size() + receiverOffset) {
                        continue;
                    }
                    function.requiredParams =
                        checked.requiredParams.value_or(checked.params.size()) + receiverOffset;
                    // The annotation gave the types, the definition gives the names — a named
                    // argument at a call site needs both.
                    function.paramNames = checked.paramNames;
                }
            }
        }
    }

    // make-block functions have an implicit `this` receiver, not a regular param — checkCall's UFCS
    // desugaring (receiver as argument 0) would mis-count their arity, so they're checked (body
    // inference still runs above) but not registered for call-site checking. A make-block function
    // defined with `let` (no `:>` annotation) still has to be visible as a local function:
    // m_receiverSignatures was populated ONLY from `:>` declarations, so `make Vec2 do let
    // to(target) -> String? ... end` registered nothing and every `v.to(String)` call resolved to
    // the prelude's generic `to` instead — on BEAM that lowered to `kex_prelude:to`, ignoring the
    // module's own `to__Vec2`.
    if (m_inMakeBlock && m_currentMakeType &&
        !hasAnnotatedSignatureForReceiver(
            def.name, m_currentMakeType,
            def.clauses.empty()
                ? 0
                : def.clauses[0].params.size() - (definition.receiverIsFirstParam ? 1 : 0),
            m_currentMakeModule)) {
        // A function reaches its receiver implicitly through `this`, or as a first parameter that
        // MATCHES the receiver: `let head(@[x | _])`, `let rangeStart(x.._)`. Only the implicit
        // form needs a receiver prepended — doing it for the pattern form invents a wrong arity and
        // makes `list.head` look like a 1-of-2 argument call. A plain named parameter (`let
        // to(target)`) is an ordinary argument. A constructor pattern in first position is the
        // type-selector idiom (`let to(String) -> String?`), an ARGUMENT naming the conversion
        // target — not a receiver match like `@[x | _]` or `x.._`.
        auto& existing = m_receiverSignatures[def.name];
        for (const auto& signature : definition.signatures) {
            Signature withReceiver = signature;
            withReceiver.makeModule = m_currentMakeModule;
            withReceiver.typeValueOwner = typeValueOwner(m_currentMakeType);
            withReceiver.receiverBounds = m_currentMakeBounds;
            if (!definition.receiverIsFirstParam) {
                withReceiver.params.insert(withReceiver.params.begin(), m_currentMakeType);
            }
            if (!definition.receiverIsFirstParam) {
                withReceiver.requiredParams =
                    withReceiver.requiredParams.value_or(signature.params.size()) + 1;
            }
            generalizeTargetVariables(withReceiver, m_currentMakeType);
            // One clause, one signature: the checked body replaces what the pre-pass registered for
            // it. Kept beside it, the placeholder (`Files -> A -> B`) and the checked `Files -> A
            // -> String?` were two candidates, and `this.canned(path)` an overload left to the
            // value. A trait default's clause is registered once per implementing type too: each of
            // those copies is the checked body with `This` that type.
            const bool traitDefault =
                signature.clause && m_traitDefaultClauses.contains(signature.clause);
            if (traitDefault) {
                for (auto& other : existing) {
                    if (other.clause != signature.clause || other.params.empty()) {
                        continue;
                    }
                    const auto inheritor = resolve(other.params.front());
                    if (isThisPlaceholder(inheritor)) {
                        continue;
                    }
                    // A default written with its requirement keeps what the declaration made of it
                    // for this type.
                    if (const auto trait = m_traitDefaultClauses.find(signature.clause);
                        trait != m_traitDefaultClauses.end() &&
                        m_traitDefaultDeclarations.contains({trait->second, def.name})) {
                        continue;
                    }
                    auto bound = withReceiver;
                    for (auto& param : bound.params) {
                        param = bindThis(param, inheritor);
                    }
                    bound.result = bindThis(bound.result, inheritor);
                    // What the clause writes is its contract, which this copy read with the type's
                    // claim (`-> T?` is `Char?` for `implement: Enumerable<Char>`): only what it
                    // leaves unwritten comes from the body.
                    const auto& written = *signature.clause;
                    const std::size_t offset = definition.receiverIsFirstParam ? 0 : 1;
                    if (written.returnAnnotation && other.result) {
                        bound.result = other.result;
                    }
                    if (bound.params.size() == other.params.size()) {
                        for (std::size_t i = 0; i < written.params.size(); ++i) {
                            if (written.params[i].type && i + offset < bound.params.size()) {
                                bound.params[i + offset] = other.params[i + offset];
                            }
                        }
                    }
                    bound.makeModule = other.makeModule;
                    bound.receiverBounds = other.receiverBounds;
                    other = std::move(bound);
                }
            }
            // Clauses of one default are one function: rebound, `repeat(0)` and `repeat(n:
            // Integer)` both take `(Word, Integer)`, which kept apart read as an ambiguous
            // overload. The first stays, as the first registration does for a `make` function's own
            // clauses.
            if (traitDefault) {
                for (auto later = existing.begin(); later != existing.end();) {
                    later = std::any_of(
                                existing.begin(), later,
                                [&](const Signature& earlier) {
                                    return sameFunction(earlier, *later) &&
                                           earlier.makeModule == later->makeModule;
                                })
                                ? existing.erase(later)
                                : std::next(later);
                }
            }
            const auto placeholder =
                std::find_if(existing.begin(), existing.end(), [&](const Signature& other) {
                    return other.clause == signature.clause;
                });
            if (signature.clause && !traitDefault && placeholder != existing.end()) {
                *placeholder = std::move(withReceiver);
                continue;
            }
            const bool duplicate =
                std::any_of(existing.begin(), existing.end(), [&](const Signature& other) {
                    return sameFunction(other, withReceiver) &&
                           other.makeModule == withReceiver.makeModule;
                });
            if (!duplicate) {
                existing.push_back(std::move(withReceiver));
            }
        }
    }
}

auto TypeChecker::publishFreeFunction(DefinitionCheck& definition) -> void {
    const auto& def = definition.def;
    // What this definition contributes, for the qualified publication below — NOT the accumulated
    // bare-name set, which holds every same-named function of every module checked so far.
    std::vector<Signature> publishable;
    // If a declared signature already exists, update its result type with the inferred one (keeping
    // declared params) and keep one entry.
    if (definition.hasDeclaredContracts) {
        auto& sigs = m_userSignatures[def.name];
        // Replace the placeholder declared sig with the fully-checked one.
        if (definition.declared && !definition.signatures.empty()) {
            auto placeholder =
                std::find_if(sigs.begin(), sigs.end(), [&](const Signature& candidate) {
                    // Another module's same-named function is not this one's placeholder, however
                    // alike their parameters.
                    if (candidate.declaringModule != m_currentModulePath) {
                        return false;
                    }
                    if (candidate.params.size() != definition.declared->params.size()) {
                        return false;
                    }
                    for (size_t i = 0; i < candidate.params.size(); ++i) {
                        if (!typesEqual(candidate.params[i], definition.declared->params[i])) {
                            return false;
                        }
                    }
                    return true;
                });
            auto checkedInterface = definition.signatures[0];
            const bool hasInlineParamContract =
                !def.clauses.empty() &&
                std::any_of(
                    def.clauses[0].params.begin(), def.clauses[0].params.end(),
                    [](const auto& param) { return param.type && *param.type; });
            if (hasInlineParamContract) {
                // The standalone annotation is the public relationship (notably A -> A for
                // IO.inspect), while an inline trait annotation supplies the implementation's
                // dictionary constraint. Do not erase the declared relationship with the narrower
                // body-checking parameter type.
                checkedInterface = *definition.declared;
                checkedInterface.requiredParams = definition.signatures[0].requiredParams;
                checkedInterface.isFoul = definition.signatures[0].isFoul;
                checkedInterface.paramNames = definition.signatures[0].paramNames;
            }
            publishable.push_back(checkedInterface);
            if (placeholder != sigs.end()) {
                *placeholder = checkedInterface;
            } else {
                sigs.push_back(std::move(checkedInterface));
            }
        } else if (!definition.signatures.empty()) {
            // Several same-arity contracts leave `declared` null by multiplicity (Integer.parse
            // radix:/culture:): the body still checked fine, so append its signature for call sites
            // — but only where a sibling already published. Never assign here: that would wipe the
            // pre-pass contracts a single-body overload set like FS.File.open resolves against. An
            // arity no contract declares keeps its silent treatment (the annotation/body warning
            // above already spoke).
            const auto arity = def.clauses.empty() ? size_t(0) : def.clauses.front().params.size();
            size_t matching = 0;
            if (definition.scopedDeclared != m_scopedDeclaredSignatures.end()) {
                for (const auto& contract : definition.scopedDeclared->second) {
                    if (contract.params.size() == arity && ++matching > 1) {
                        break;
                    }
                }
            }
            if (matching > 1) {
                for (auto& sig : definition.signatures) {
                    m_userSignatures[def.name].push_back(sig);
                }
                if (!m_currentModulePath.empty()) {
                    const auto key = kex::mangle::qualify(m_currentModulePath, def.name);
                    if (m_qualifiedPublished.contains(key)) {
                        for (const auto& sig : definition.signatures) {
                            m_userSignatures[key].push_back(sig);
                        }
                    }
                }
            }
        }
    } else {
        publishable = definition.signatures;
        // The first check of this module's function of the name replaces what stood in for it until
        // now; a further one (a typed overload) joins it. Another module's functions of the name
        // stay: replaced too, a `using`'s private `post` hid the `post` of the next.
        auto& known = m_userSignatures[def.name];
        const auto own = m_currentModulePath.empty()
                             ? def.name
                             : kex::mangle::qualify(m_currentModulePath, def.name);
        if (m_checkedFunctions.insert(own).second) {
            std::erase_if(known, [&](const Signature& signature) {
                return signature.declaringModule == m_currentModulePath;
            });
        }
        known.insert(
            known.end(), std::make_move_iterator(definition.signatures.begin()),
            std::make_move_iterator(definition.signatures.end()));
    }
    publishQualifiedSignatures(def.name, publishable);
}

} // namespace kex::semantic
