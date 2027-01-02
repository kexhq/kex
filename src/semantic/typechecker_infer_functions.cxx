// The type of an expression, by kind (TypeChecker::inferExpr): calls by name, blocks and captures.
#include "../ast/call_form.hxx"
#include "../common/mangle.hxx"
#include "typechecker.hxx"
#include "analyzer.hxx"
#include "typechecker_internal.hxx"
#include "../common/well_known.hxx"
#include <algorithm>
#include <cctype>
#include <functional>
#include <set>
#include <utility>

namespace kex::semantic {

using namespace kex::semantic::detail;

// `f(x, a)` is `x.f(a)` written another way (kexhq/kex#1588). Where only a function called on a
// value has the name, the call becomes that form, before anything else reads it: the checker and
// both backends then treat the two as the one call they are. Whether `expr` was one.
auto TypeChecker::callOnFirstArgument(const ast::Expr& expr) -> bool {
    const auto* call = std::get_if<ast::FunctionCall>(&expr.kind);
    if (!call || call->args.empty() || !call->args.front() || call->reifiedConstructor ||
        constructorInfo(call->name, {}) || holdsFunction(*call->args.front()) ||
        reachesTestBuiltin(call->name) || lookupVar(call->name)) {
        return false;
    }
    const auto given = call->args.size() + call->namedArgs.size() + bool(call->block);
    // A plain function of the program in scope, or one a `using` brings in from a unit compiled
    // apart, and a function of a `make`, both for this number of arguments: the one that fits best
    // is meant (chooseMatch). With none of a `make`, the plain one is. One without parameters may
    // hold a function, which is called.
    std::vector<Signature> plain;
    std::set<std::string> hidden;
    if (const auto* reached = reachableFreeFunctions(call->name, false, plain, hidden)) {
        plain = std::vector<Signature>(*reached);
    }
    for (const auto* function : usingImportedFunctions(call->name, /*asFunction=*/false)) {
        plain.push_back(function->signature);
    }
    const auto madeHere = [&] {
        const auto made = m_receiverSignatures.find(call->name);
        if (made != m_receiverSignatures.end() &&
            std::ranges::any_of(made->second, [&](const Signature& signature) {
                return !fromLibrary(signature) && signature.takes(given);
            })) {
            return true;
        }
        if (!m_importedInterfaces) {
            return false;
        }
        const auto found = m_importedInterfaces->receiverFunctions.find(call->name);
        return found != m_importedInterfaces->receiverFunctions.end() &&
               std::ranges::any_of(found->second, [&](const ImportedFunction& function) {
                   return function.isReceiverFunction && !function.isConstructor &&
                          !fromLibrary(function.signature) && function.signature.takes(given);
               });
    };
    if (!plain.empty() &&
        (!madeHere() || std::ranges::any_of(plain, [](const Signature& signature) {
            return signature.params.empty();
        }))) {
        return false;
    }
    // A module or a type is no value: `f(String)` is not `String.f`.
    if (const auto* upper = std::get_if<ast::UpperIdentifier>(&call->args.front()->kind);
        upper && !constantType(upper->name) && !nullaryConstructorType(upper->name)) {
        return false;
    }
    const auto& name = call->name;
    // An imported function declared for a type is reached through its value wherever it is from; of
    // the plain ones, the prelude's are called on a value too (`to`).
    const auto importedOnValues = [&] {
        if (!m_importedInterfaces) {
            return false;
        }
        const auto found = m_importedInterfaces->receiverFunctions.find(name);
        return found != m_importedInterfaces->receiverFunctions.end() &&
               std::ranges::any_of(found->second, [&](const ImportedFunction& function) {
                   return (function.isReceiverFunction && !function.isConstructor) ||
                          function.sourceModule == kFileLevelPreludeModule;
               });
    };
    const bool calledOnValues =
        m_receiverSignatures.contains(name) || name == names::kSupportsCall ||
        findCompileTimeIntrinsic(name, call->args.size() - 1) || importedOnValues();
    if (!calledOnValues) {
        return false;
    }
    // Inside a `make` block or a trait, `f(a)` may leave out `this` (ownFunctionOnThis).
    if (takenOnThis(name, given)) {
        return false;
    }
    if (m_currentTrait &&
        std::ranges::any_of(m_currentTrait->requiredFunctions, [&](const auto& r) {
            return r.name == name && r.params.size() == given;
        })) {
        return false;
    }
    // The node is the Program's, which the caller holds mutably (see passBlockByLabel).
    ast::callOnFirstArgument(const_cast<ast::Expr&>(expr));
    return true;
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::FunctionCall& node) -> TypePtr {
    // Its own, for a constructor's values: no argument is written there.
    const auto expectedValue = std::exchange(m_branchExpectation, nullptr);
    // A call of a local function the rescued body bound.
    if (const auto local = lookupVar(node.name);
        local && std::holds_alternative<FuncType>(resolve(local)->kind)) {
        rescueCannotSee(node.name, expr.location);
    }
    // A record is built with braces, not called: `Point(x: 1, y: 2)` was accepted with any
    // arguments, and neither backend runs it.
    if (!node.reifiedConstructor && recordCalledLikeFunction(node.name)) {
        for (const auto& arg : node.args) {
            if (arg) {
                inferExpr(*arg);
            }
        }
        for (const auto& [_, arg] : node.namedArgs) {
            if (arg) {
                inferExpr(*arg);
            }
        }
        error(diag::Code::RecordCalledLikeFunction, expr.location, {{"name", node.name}});
        return Type::unknown();
    }
    std::vector<TypePtr> argTypes;
    // First pass: infer concrete args; defer lambdas with parameters until the selected signature
    // can provide contextual types.
    std::vector<std::pair<size_t, size_t>> contextualLambdas;
    for (size_t i = 0; i < node.args.size(); i++) {
        if (node.args[i] && holdsFunction(*node.args[i])) {
            argTypes.push_back(Type::unknown()); // placeholder
            contextualLambdas.emplace_back(i, i);
        } else {
            argTypes.push_back(node.args[i] ? inferExpr(*node.args[i]) : Type::unknown());
        }
    }
    // A block passed by label is typed from that parameter too, as a positional one is below.
    // Inferred on its own, its parameter had no type, so `t.text(:c)` was left to run-time
    // dispatch, which could not find `text` (kexhq/kex#499).
    std::vector<size_t> labelledLambdas;
    for (size_t i = 0; i < node.namedArgs.size(); ++i) {
        const auto& arg = node.namedArgs[i].second;
        const auto* lambda = arg ? std::get_if<ast::Lambda>(&arg->kind) : nullptr;
        // A collecting block moved here from the trailing position (passBlockByLabel) is typed as a
        // block, or its body would read as one value rather than a list on the next check.
        if ((lambda && (!lambda->params.empty() || lambda->collection)) ||
            (arg && !writtenFunction(*arg) && holdsFunction(*arg))) {
            argTypes.push_back(Type::unknown()); // placeholder
            labelledLambdas.push_back(i);
        } else {
            argTypes.push_back(arg ? inferExpr(*arg) : Type::unknown());
        }
    }
    const auto asWritten = writtenArgs(node);
    // Second pass: infer lambdas with parameter hints from the signature.
    for (const auto& [argIdx, rawIdx] : contextualLambdas) {
        const auto& arg = *node.args[rawIdx];
        if (const auto payload =
                expectedPayload(node.name, {}, rawIdx, node.args.size(), expectedValue)) {
            argTypes[argIdx] = inferHolding(arg, payload);
        } else if (writtenFunction(arg)) {
            argTypes[argIdx] =
                inferBlock(arg, resolveArgHints(node.name, argTypes, asWritten, argIdx, false));
        } else {
            const auto whole =
                resolveArgHints(node.name, argTypes, asWritten, argIdx, false, HintFor::Value);
            argTypes[argIdx] = inferHolding(arg, whole.empty() ? nullptr : whole.front());
        }
    }
    if (!labelledLambdas.empty()) {
        const std::vector<TypePtr> positional(
            argTypes.begin(), argTypes.begin() + static_cast<std::ptrdiff_t>(node.args.size()));
        std::vector<std::pair<std::string, TypePtr>> labelled;
        for (std::size_t i = 0; i < node.namedArgs.size(); ++i) {
            labelled.emplace_back(node.namedArgs[i].first, argTypes[node.args.size() + i]);
        }
        for (const auto index : labelledLambdas) {
            const auto& [label, arg] = node.namedArgs[index];
            auto& type = argTypes[node.args.size() + index];
            if (std::holds_alternative<ast::Lambda>(arg->kind)) {
                type = inferBlock(
                    *arg, namedArgHints(node.name, label, positional, labelled, asWritten, false));
            } else {
                const auto whole = namedArgHints(
                    node.name, label, positional, labelled, asWritten, false, HintFor::Value);
                type = inferHolding(*arg, whole.empty() ? nullptr : whole.front());
            }
        }
    }
    if (node.block) {
        bool collection = false;
        bool undecided = false;
        std::string skippedTo;
        const auto* written = std::get_if<ast::Lambda>(&(**node.block).kind);
        auto hints = resolveBlockHints(
            node.name, argTypes, asWritten, false, &collection, &skippedTo,
            written ? std::optional(written->params.size()) : std::nullopt, &undecided);
        if (collection) {
            if (auto* lambda = std::get_if<ast::Lambda>(&(**node.block).kind)) {
                lambda->collection = true;
            }
        }
        const auto* outerTestBlock = std::exchange(
            m_testBlock, written && reachesTestBuiltin(node.name) ? written : nullptr);
        auto blockType = inferBlock(**node.block, hints);
        m_testBlock = outerTestBlock;
        // Whether the block is collected depends on the overload, so what it answers is not known
        // before that is.
        if (undecided && written && written->params.empty()) {
            blockType = Type::unknown();
        }
        argTypes.push_back(std::move(blockType));
        passBlockByLabel(node, skippedTo);
    }
    // Declared by a merged dependency's file outside its module: that file's own name, undefined
    // here as it is where the file is compiled apart.
    if (reportOtherFilesTopLevel(UndefinedKind::Function, node.name, expr.location)) {
        return Type::unknown();
    }
    if (auto constructed = constructorResultType(node.name, argTypes)) {
        checkConstructorPayloads(node.name, argTypes, writtenArgs(node), expr.location);
        const auto* adt = decideConstructor(expr, constructed, node.name);
        // A module's constructor is its function, `FS.ReadFailed`.
        if (adt) {
            if (const auto dot = adt->name.rfind('.'); dot != std::string::npos) {
                m_calledFunctions[&expr] = adt->name.substr(0, dot) + "." + node.name;
            }
        }
        return constructed;
    }
    // A module's constructor named bare where no `using` brings it in (`ReadFailed(path)` outside
    // `FS`): written `FS.ReadFailed`.
    if (!lookupVar(node.name) && !constructorInfo(node.name, {})) {
        if (const auto declaring = moduleOfUnreachableConstructor(node.name); !declaring.empty()) {
            reportConstructorOutOfScope(node.name, expr.location);
            return Type::unknown();
        }
    }
    if (reportHiddenImport(expr, node, argTypes)) {
        return Type::unknown();
    }
    if (auto function = bareCallOnThis(expr, node, argTypes)) {
        return function;
    }
    return checkCall(node.name, argTypes, expr.location, false, nullptr, &expr);
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::Lambda& node) -> TypePtr {
    // Lambda used as a value (not a trailing block — that path goes
    // through inferBlock). Infer param types and body, return a proper
    // FuncType so call-site checking can validate the argument types.
    //
    // A `return` in it is not one of the enclosing function's: the
    // lambda may be called after that function has returned, and
    // then it is the lambda's own value (spec/return_in_block_scope).
    // So it is not checked against the function's declared result.
    const auto outerReturns = std::exchange(m_clauseReturns, nullptr);
    if (node.params.empty()) {
        m_blockDepth++;
        BlockTries blockTries(m_clauseTries, m_clauseTriesDepth, m_blockDepth);
        pushScope();
        const auto frame = enterBlock(node);
        const auto bound = bodyBindings();
        auto bodyType = inferBody(node.body);
        if (node.rescue) {
            checkRescue(*node.rescue, &bound);
        }
        popScope();
        m_blockDepth--;
        m_clauseReturns = outerReturns;
        return Type::func({}, blockFailingResult(node, blockTries.tries, resolve(bodyType)));
    }
    pushScope();
    const auto frame = enterBlock(node);
    std::vector<TypePtr> paramTypes;
    std::unordered_map<std::string, TypePtr> genericVars;
    for (const auto& param : node.params) {
        auto pt = param.type ? resolveTypeExpr(**param.type, genericVars) : freshTypeVar();
        paramTypes.push_back(pt);
        if (param.name != "_") {
            defineVar(param.name, pt, {false, false, param.location.line, param.location.column});
            if (m_recordsNames && param.location.line > 0) {
                m_bindingSites.emplace_back(param.name, param.location);
            }
            // Value-position lambdas need the same tooling binding as contextual/trailing blocks.
            // Without it `{ |name| ... }` had no local hover entry and the LSP fell through to an
            // unrelated exported symbol with the same name.
            m_patternBindings.push_back(
                {param.name, param.location.line > 0 ? param.location : expr.location, pt});
        }
    }
    m_blockDepth++;
    BlockTries blockTries(m_clauseTries, m_clauseTriesDepth, m_blockDepth);
    const auto bound = bodyBindings();
    auto bodyType = inferBody(node.body);
    if (node.rescue) {
        checkRescue(*node.rescue, &bound);
    }
    m_blockDepth--;
    m_clauseReturns = outerReturns;
    auto resultType = resolve(bodyType);
    if (node.returnAnnotation) {
        auto declared = resolveTypeExpr(**node.returnAnnotation, genericVars);
        expect(
            node.body.empty() ? nullptr : node.body.back().get(), resultType, declared,
            expr.location);
        resultType = declared;
    }
    resultType = blockFailingResult(node, blockTries.tries, resultType);
    popScope();
    // Resolve param types after body inference — body may have constrained them.
    for (auto& pt : paramTypes) {
        pt = resolve(pt);
    }
    return Type::func(std::move(paramTypes), resultType);
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::ShorthandLambda& node) -> TypePtr {
    return inferExpr(*node.lambda);
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::CurryPlaceholder&) -> TypePtr {
    return Type::unknown();
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::CurryExpr& node) -> TypePtr {
    // `~senderGone(sender)` in a `serving` block: one of its own `async slot`s with its arguments,
    // a Message to the server, data rather than a function (Decision 9).
    if (!node.isOperator && node.module.empty() && m_currentMakeType &&
        node.argGroups.size() <= 1) {
        if (const auto waits = servingSlotWaits(m_currentMakeType, node.name); waits && !*waits) {
            std::vector<TypePtr> argTypes;
            if (!node.argGroups.empty()) {
                for (const auto& arg : node.argGroups.front()) {
                    argTypes.push_back(arg ? inferExpr(*arg) : Type::unknown());
                }
            }
            const auto state = resolve(m_currentMakeType);
            const Signature* slot = nullptr;
            if (const auto found = m_receiverSignatures.find(node.name);
                found != m_receiverSignatures.end()) {
                for (const auto& signature : found->second) {
                    if (signature.params.size() == argTypes.size() + 1 &&
                        typesEqual(resolve(signature.params.front()), state)) {
                        slot = &signature;
                        break;
                    }
                }
            }
            if (slot) {
                for (std::size_t i = 0; i < argTypes.size(); ++i) {
                    const auto& param = slot->params[i + 1];
                    const auto& value = node.argGroups.front()[i];
                    expect(value.get(), argTypes[i], param, value->location);
                }
            } else {
                error(
                    diag::Code::SlotMessageArity, expr.location,
                    {{"name", node.name}, {"given", std::to_string(argTypes.size())}});
            }
            return Type::named("SlotMessage", {m_currentMakeType});
        }
    }
    decideCapture(expr, node);
    // `~M.wrap`, `~T.combine`: a requirement through a bounded type letter is the call `M.wrap(x)`
    // / `T.combine(a, b)` is, never a function found by its name (kexhq/kex#902).
    if (!node.isOperator && !node.module.empty() && node.argGroups.empty() &&
        m_bodyTypeVars.contains(node.module) && !lookupVar(node.module)) {
        if (auto owned = decideCaptureAsOwnerCall(expr, node)) {
            return owned;
        }
    }
    std::vector<Signature> candidates;
    // `~String.split("a b")`: a function of the type the module names, its receiver the first
    // written argument.
    bool ofOwnerType = false;
    if (node.isOperator) {
        Signature signature;
        signature.name = node.name;
        if (node.name == "!") {
            signature.params = {Type::boolean()};
            signature.result = Type::boolean();
        } else if (node.name == "&&" || node.name == "||") {
            signature.params = {Type::boolean(), Type::boolean()};
            signature.result = Type::boolean();
        } else {
            auto operand = freshTypeVar();
            signature.params = {operand, operand};
            if (node.name == "==" || node.name == "!=" || node.name == "<" || node.name == ">" ||
                node.name == "<=" || node.name == ">=") {
                signature.result = Type::boolean();
            } else {
                signature.result = operand;
            }
        }
        candidates.push_back(std::move(signature));
    } else if (node.module.empty()) {
        // A bare capture reaches what a call of the name would: a local function first (`let
        // wrap(...)` inside `main` shadows the prelude's `wrap`), then the functions of the name.
        std::vector<Signature> visible;
        std::set<std::string> hidden;
        if (const auto local = lookupVar(node.name)) {
            if (const auto* function = std::get_if<FuncType>(&resolve(local)->kind)) {
                Signature signature;
                signature.name = node.name;
                signature.params = function->params;
                signature.result = function->result;
                candidates.push_back(std::move(signature));
            }
        }
        if (const auto* reached = candidates.empty()
                                      ? reachableFreeFunctions(node.name, false, visible, hidden)
                                      : nullptr) {
            candidates = *reached;
        }
        if (candidates.empty()) {
            candidates = importedCandidateSignatures(node.name);
        }
        // Or one a `using` brings in from a module compiled apart (`~matches?` under `using
        // Regex`), which a bare call of the name reaches too; it went untyped.
        if (candidates.empty()) {
            for (const auto* function : usingImportedFunctions(node.name, false)) {
                candidates.push_back(function->signature);
            }
        }
        if (candidates.empty() && m_importedInterfaces && !node.name.empty() &&
            std::islower(static_cast<unsigned char>(node.name.front())) && !lookupVar(node.name) &&
            !bareNameDeclared(node.name)) {
            reportUndefined(UndefinedKind::Function, node.name, expr.location);
        }
        // `~hello.matches?` with `hello` a String: the capture is of `hello`, which no function
        // answers, and the call after it went on as Unknown, both backends failing when it ran.
        if (const auto local = lookupVar(node.name);
            candidates.empty() && local && !isOpenType(local) &&
            !std::holds_alternative<FuncType>(resolve(local)->kind)) {
            error(
                diag::Code::CaptureOfValue, expr.location,
                {{"name", node.name}, {"type", typeToString(resolve(local))}});
        }
    } else {
        // A qualified one names its module as a call would: through an alias, an enclosing module,
        // or a module a `using` opened. And as a call would, it has the module's file loaded
        // (kexhq/kex#1708).
        const auto modulePath = resolveModulePath(node.module, node.name);
        noteReferencedModule(modulePath);
        const auto key = kex::mangle::qualify(modulePath, node.name);
        if (auto user = m_userSignatures.find(key); user != m_userSignatures.end()) {
            candidates = user->second;
        }
        if (candidates.empty()) {
            candidates = importedCandidateSignatures(key);
        }
        // As a call of it would say: `~String.nope` names no function of `String`, and both
        // backends failed when it ran. A `make` function of the type the module names counts
        // (`~String.upperCase`): its receiver is the first argument.
        const bool knownModule =
            m_localModules.contains(modulePath) || m_moduleReexports.contains(modulePath) ||
            m_importedModulePaths.contains(modulePath) ||
            (m_importedInterfaces &&
             (m_importedInterfaces->modules.contains(modulePath) ||
              m_importedInterfaces->modules.contains(names::moduleAtom(modulePath))));
        const auto owner = captureOwnerType(node, expr.location);
        // Only a form in scope, as for a call: `split(re: Regex)` is String's with `using Regex`
        // alone.
        const auto onType = [&](const Signature& signature) {
            return owner && !signature.params.empty() &&
                   (signature.makeModule.empty() || makeModuleVisible(signature.makeModule)) &&
                   typesEqual(expandTypeAliases(resolve(signature.params.front())), owner);
        };
        const auto importedOnType = [&](const ImportedFunction& function) {
            return importedFunctionVisible(function, true, owner) && onType(function.signature);
        };
        bool typeHasIt = false;
        if (const auto own = m_receiverSignatures.find(node.name);
            own != m_receiverSignatures.end()) {
            typeHasIt = std::any_of(own->second.begin(), own->second.end(), onType);
        }
        if (!typeHasIt && m_importedInterfaces) {
            if (const auto imported = m_importedInterfaces->receiverFunctions.find(node.name);
                imported != m_importedInterfaces->receiverFunctions.end()) {
                typeHasIt =
                    std::any_of(imported->second.begin(), imported->second.end(), importedOnType);
            }
        }
        // `~String.upperCase` is the type's own function: the ones taking a String, never Char's.
        // Typed by nothing, a capture bound to a name (`let f = ~String.upperCase`) took any list.
        if (candidates.empty() && typeHasIt) {
            if (const auto own = m_receiverSignatures.find(node.name);
                own != m_receiverSignatures.end()) {
                std::copy_if(
                    own->second.begin(), own->second.end(), std::back_inserter(candidates), onType);
            }
            if (candidates.empty() && m_importedInterfaces) {
                if (const auto imported = m_importedInterfaces->receiverFunctions.find(node.name);
                    imported != m_importedInterfaces->receiverFunctions.end()) {
                    for (const auto& function : imported->second) {
                        if (importedOnType(function)) {
                            candidates.push_back(function.signature);
                        }
                    }
                }
            }
            // Its receiver is that type: the call it stands for is decided here, as one a known
            // receiver flows into is. With arguments written, below, once they are typed.
            if (!candidates.empty() && node.argGroups.empty()) {
                decideCaptureAsCall(expr, node, owner);
            }
            ofOwnerType = !candidates.empty();
        }
        // `~Optional.wrap`: Monad's `wrap`, a requirement with no receiver, as `Optional.wrap(x)`
        // calls it (kexhq/kex#909).
        if (candidates.empty() && !typeHasIt) {
            if (auto owned = decideCaptureAsOwnerCall(expr, node)) {
                return owned;
            }
        }
        if (candidates.empty() && knownModule && !typeHasIt) {
            error(
                diag::Code::ModuleHasNoFunction, expr.location,
                {{"module", node.module}, {"name", node.name}});
        }
    }

    if (candidates.empty()) {
        // Preserve gradual recovery for an unresolved capture while still visiting every bound
        // argument.
        int open = 0;
        for (const auto& group : node.argGroups) {
            for (const auto& arg : group) {
                if (std::holds_alternative<ast::CurryPlaceholder>(arg->kind)) {
                    ++open;
                } else {
                    inferExpr(*arg);
                }
            }
        }
        std::vector<TypePtr> params(open, Type::unknown());
        return params.empty() ? Type::unknown() : Type::func(std::move(params), Type::unknown());
    }

    if (node.argGroups.empty()) {
        std::vector<const Signature*> distinct;
        for (const auto& signature : candidates) {
            const bool duplicate =
                std::any_of(distinct.begin(), distinct.end(), [&](const Signature* other) {
                    return sameParameters(*other, signature);
                });
            if (!duplicate) {
                distinct.push_back(&signature);
            }
        }
        const bool sameArityAmbiguity =
            std::any_of(distinct.begin(), distinct.end(), [&](const Signature* left) {
                return std::any_of(distinct.begin(), distinct.end(), [&](const Signature* right) {
                    return left != right && left->params.size() == right->params.size();
                });
            });
        if (sameArityAmbiguity) {
            std::string signatures;
            for (const auto* signature : distinct) {
                signatures += "\n\n" + displaySignature(node.name, *signature);
            }
            error(
                diag::Code::AmbiguousOverloadReference, expr.location,
                {{"name", node.name}, {"signatures", signatures}});
        }
    }

    // A capture is an application of a fresh INSTANCE of the public signature. This retains
    // relationships such as A -> A -> A, while binding `~add(1)` specializes the open
    // argument/result to Integer without mutating the function's declared signature.
    std::unordered_map<int, TypePtr> instantiatedVars;
    std::function<TypePtr(const TypePtr&)> instantiate = [&](const TypePtr& type) -> TypePtr {
        if (!type) {
            return type;
        }
        return std::visit(
            [&](const auto& part) -> TypePtr {
                using Part = std::decay_t<decltype(part)>;
                if constexpr (std::is_same_v<Part, TypeVar>) {
                    auto [it, inserted] = instantiatedVars.emplace(part.id, nullptr);
                    if (inserted) {
                        it->second = freshTypeVar();
                    }
                    return it->second;
                } else {
                    return mapTypeChildren(type, instantiate);
                }
            },
            type->kind);
    };

    // With arguments written, a capture is a function: of the form taking the fewest more than were
    // written (`~String.split("sm")` is `split(sep)`'s, of a separator), as a defaulted parameter
    // stays open. A `_` written gives the shape itself: the form of exactly as many
    // (`~String.split(_, ",")`). Several forms equally near cannot be told apart: a block names
    // one. As written, for a diagnostic: `~(+)`, `~String.split`.
    const auto spelled = node.isOperator       ? "(" + node.name + ")"
                         : node.module.empty() ? node.name
                                               : node.module + "." + node.name;
    // Each written argument typed once, here: the forms it may fill are the ones its types fit.
    // Null for a `_`.
    std::vector<TypePtr> writtenArgs;
    bool holeWritten = false;
    for (const auto& group : node.argGroups) {
        for (const auto& arg : group) {
            if (std::holds_alternative<ast::CurryPlaceholder>(arg->kind)) {
                holeWritten = true;
                writtenArgs.push_back(nullptr);
            } else {
                writtenArgs.push_back(resolve(inferExpr(*arg)));
            }
        }
    }
    const auto writtenCount = writtenArgs.size();
    const auto fits = [&](const Signature& candidate) {
        for (std::size_t i = 0; i < writtenCount && i < candidate.params.size(); ++i) {
            if (writtenArgs[i] &&
                !argMatchesParam(writtenArgs[i], instantiate(candidate.params[i]))) {
                return false;
            }
        }
        return true;
    };
    // A form of the first argument's own type before one it merely fits (`~s.contains?` is
    // String's, not Enumerable's).
    const auto ownForm = [&](const Signature& candidate) {
        return !writtenArgs.empty() && writtenArgs.front() && !candidate.params.empty() &&
               typesEqual(
                   expandTypeAliases(resolve(candidate.params.front())),
                   expandTypeAliases(writtenArgs.front()));
    };
    const Signature* fitting = &candidates.front();
    if (writtenCount > 0) {
        const bool anyFits = std::any_of(candidates.begin(), candidates.end(), fits);
        const Signature* exact = nullptr;
        std::vector<const Signature*> nearest;
        for (const auto& candidate : candidates) {
            if (anyFits && !fits(candidate)) {
                continue;
            }
            const auto size = candidate.params.size();
            if (size == writtenCount && (!exact || (!ownForm(*exact) && ownForm(candidate)))) {
                exact = &candidate;
            }
            if (size <= writtenCount) {
                continue;
            }
            if (!nearest.empty() && size > nearest.front()->params.size()) {
                continue;
            }
            if (!nearest.empty() && size < nearest.front()->params.size()) {
                nearest.clear();
            }
            if (std::none_of(nearest.begin(), nearest.end(), [&](const Signature* o) {
                    return sameParameters(*o, candidate);
                })) {
                nearest.push_back(&candidate);
            }
        }
        // Of the forms left, one for the first argument's own type, else one for a type over one
        // for a trait (`~xs.contains?` is the list's, not Enumerable's), as a call prefers it.
        const auto traitForm = [&](const Signature& candidate) {
            if (candidate.params.empty()) {
                return false;
            }
            const auto first = resolve(candidate.params.front());
            const auto* named = std::get_if<NamedType>(&first->kind);
            return std::holds_alternative<ConstrainedType>(first->kind) ||
                   (named && m_traits.get(named->name));
        };
        const auto narrow = [&](const auto& keep) {
            if (nearest.size() > 1 &&
                std::any_of(
                    nearest.begin(), nearest.end(), [&](const Signature* s) { return keep(*s); })) {
                std::erase_if(nearest, [&](const Signature* s) { return !keep(*s); });
            }
        };
        narrow(ownForm);
        narrow([&](const Signature& s) { return !traitForm(s); });
        if (exact && (holeWritten || nearest.empty())) {
            fitting = exact;
        } else if (nearest.size() > 1) {
            std::string signatures;
            for (const auto* signature : nearest) {
                signatures += "\n\n" + displaySignature(node.name, *signature);
            }
            error(
                diag::Code::CaptureFormAmbiguous, expr.location,
                {{"name", spelled},
                 {"count", std::to_string(writtenCount)},
                 {"signatures", signatures}});
            return Type::unknown();
        } else if (!nearest.empty()) {
            fitting = nearest.front();
        }
    }
    const auto& selected = *fitting;
    if (!node.isOperator) {
        m_captureSignatures[&expr] = selected;
    }
    std::vector<TypePtr> params;
    for (const auto& param : selected.params) {
        params.push_back(instantiate(param));
    }
    auto resultType = instantiate(selected.result);
    std::vector<TypePtr> remaining;
    size_t position = 0;
    // The type at each written position, bound or `_`, in order: the call decided below takes them
    // as written.
    std::vector<TypePtr> writtenTypes;
    for (const auto& group : node.argGroups) {
        for (const auto& arg : group) {
            if (position >= params.size()) {
                ++position;
                continue;
            }
            if (std::holds_alternative<ast::CurryPlaceholder>(arg->kind)) {
                writtenTypes.push_back(params[position]);
                remaining.push_back(params[position++]);
                continue;
            }
            auto actual = writtenArgs[position];
            writtenTypes.push_back(actual);
            auto expected = resolve(params[position++]);
            if (auto* variable = std::get_if<TypeVar>(&expected->kind)) {
                unifyVar(variable->id, actual);
            } else if (auto* variable = std::get_if<TypeVar>(&actual->kind)) {
                if (!deferIfPending(actual, expected, arg->location)) {
                    unifyVar(variable->id, expected);
                }
            } else if (!argMatchesParam(actual, expected)) {
                typeMismatch(arg->location, expected, actual);
            } else {
                // The form's letters inside it take the argument's types: `~xs.contains?` on a
                // `[Integer]` is of an Integer, not of any `A`, and so is the call it stands for.
                // Only the form's own letters bind.
                unify(expected, actual, /*bindRight=*/false);
            }
        }
    }
    while (position < params.size()) {
        remaining.push_back(params[position++]);
    }
    for (auto& param : remaining) {
        param = resolve(param);
    }
    resultType = resolve(resultType);

    // `~startsWith?(prefix)`: lowering knows no arity for a function of a receiver, and took
    // `(prefix)` for a whole call of a local `startsWith?` (a BEAM compile error). The call it
    // stands for is decided as a capture with no arguments is, the first written argument its
    // receiver: `__capture.startsWith?(__capture1)`. So is one through the type it is a function of
    // (`~String.split("sm")`), which had no call decided and failed to compile on the BEAM.
    // `~banner` names the function, even one of no parameters: a `() -> String` to call later.
    // Arguments that fill every parameter (`~add(1, 2)`) leave no function: the call is written
    // without `~`.
    if (remaining.empty() && !node.argGroups.empty()) {
        error(diag::Code::CaptureGivenEveryArgument, expr.location, {{"name", spelled}});
        return resultType;
    }
    if (!node.isOperator && !writtenTypes.empty() && writtenTypes.size() <= params.size() &&
        ((node.module.empty() && !lookupVar(node.name)) || ofOwnerType)) {
        std::vector<TypePtr> extra(writtenTypes.begin() + 1, writtenTypes.end());
        for (auto i = writtenTypes.size(); i < params.size(); ++i) {
            extra.push_back(resolve(params[i]));
        }
        decideCaptureAsCall(expr, node, resolve(writtenTypes.front()), extra);
    }
    return Type::func(std::move(remaining), resultType);
}

} // namespace kex::semantic
