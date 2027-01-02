// Call lowering functions of Lowering, out of line (see lowering.hxx).
#include "lowering.hxx"
#include "runtime_modules.hxx"
#include "primitives.hxx"
#include "../common/name_case.hxx"
#include "../common/named_arguments.hxx"
#include <algorithm>

namespace kex::ir {

auto Lowering::lowerFunctionCall(const ast::Expr& e, const ast::FunctionCall& n) -> ExprPtr {
    // `f(x, a)` the checker decided as `x.f(a)`: the function it reaches
    // through its first argument, as that form would (kexhq/kex#1588).
    if (auto decided = lowerLetterReceiverCall(e, n.args, n.block)) {
        return decided;
    }
    // The types its callee needs passed (§12 step 7), after its arguments,
    // whichever way the call itself is lowered.
    if (const auto* types = hir->typeArgumentsOf(e); types && m_passingTypesFor != &e) {
        const auto* outer = std::exchange(m_passingTypesFor, &e);
        auto lowered = lowerFunctionCall(e, n);
        m_passingTypesFor = outer;
        appendTypeArguments(lowered, *types);
        return lowered;
    }
    // The function the checker resolved the name to (`using` and scope
    // applied): one of this unit's modules', or one compiled apart. A local
    // binding of the name still wins.
    const auto called = subst.count(n.name) ? std::string{} : hir->calledFunctionOf(e);
    const auto ownModuleFunction = moduleFunctions.find(called);
    // The module function's key, for its parameter names and defaults.
    const auto calledKey = ownModuleFunction != moduleFunctions.end() ? called : std::string{};
    if (!called.empty() && ownModuleFunction == moduleFunctions.end() && externalModules &&
        externalModules->exportToBeamFn.count(called)) {
        return lowerExternalImportCall(n, called);
    }
    // Named args → reorder into the callee's positional slots by param
    // name; then positional args (and a trailing block) fill remaining
    // slots in order, leftovers default to None. Mirrors the string
    // emitter / Evaluator::callFunction (spec/optional_parens_do.kex).
    if (!n.namedArgs.empty()) {
        // A named-arg call through a local bound by a bare `~name`
        // capture (`let f = ~greet; f(loud: true, name: "Ada")`): `f` is
        // a lexical local, not a declared function, so `fnParamNames`
        // has no entry for "f" — resolve through the capture's real
        // origin instead of falling through to the "unknown function"
        // error, and apply the local (a runtime fun value) via
        // CallIndirect rather than a static call, matching how a
        // positional call through the same local is already lowered
        // (kexhq/kex#309).
        if (subst.count(n.name)) {
            if (auto origin = curryOrigin.find(n.name); origin != curryOrigin.end()) {
                if (auto oit = fnParamNames.find(origin->second); oit != fnParamNames.end()) {
                    if (auto declared = fnAllParamNames.find(origin->second);
                        declared != fnAllParamNames.end()) {
                        for (const auto& [label, _] : n.namedArgs) {
                            if (!declared->second.count(label)) {
                                return unknownNamedArgument(origin->second, label);
                            }
                        }
                    }
                    const auto& pnames = oit->second;
                    std::vector<Binding> binds;
                    std::vector<std::string> labels;
                    for (const auto& [label, _] : n.namedArgs) {
                        labels.push_back(label);
                    }
                    const auto placed =
                        placeArguments(pnames, labels, n.args.size() + bool(n.block));
                    std::vector<ExprPtr> slots(pnames.size());
                    for (size_t i = 0; i < n.namedArgs.size(); ++i) {
                        if (placed.labelSlots[i] != PlacedArguments::npos) {
                            slots[placed.labelSlots[i]] = atomize(n.namedArgs[i].second, binds);
                        }
                    }
                    std::vector<ExprPtr> positional;
                    for (const auto& a : n.args) {
                        positional.push_back(atomize(a, binds));
                    }
                    if (n.block) {
                        positional.push_back(atomize(*n.block, binds));
                    }
                    for (size_t k = 0; k < positional.size(); ++k) {
                        if (placed.positionalSlots[k] != PlacedArguments::npos) {
                            slots[placed.positionalSlots[k]] = std::move(positional[k]);
                        }
                    }
                    for (auto& s : slots) {
                        if (!s) {
                            s = lit(LitKind::None, "none");
                        }
                    }
                    auto ex = std::make_unique<Expr>();
                    ex->node = CallIndirect{var(currentName(n.name)), std::move(slots), false};
                    return wrapLets(binds, std::move(ex));
                }
            }
        }
        auto it = fnParamNames.find(n.name);
        std::string emittedName = prefixSymbol(n.name);
        // The import this scope names, ahead of the scan below, which
        // takes whichever module happens to declare the name first.
        if (it == fnParamNames.end()) {
            if (const auto& key = calledKey; !key.empty()) {
                if (auto pit = fnParamNames.find(key); pit != fnParamNames.end()) {
                    it = pit;
                    emittedName = moduleFunctions.at(key);
                }
            }
        }
        if (it == fnParamNames.end()) {
            for (const auto& [key, val] : moduleFunctions) {
                auto dot = key.rfind('.');
                if (dot != std::string::npos && key.substr(dot + 1) == n.name) {
                    auto pit = fnParamNames.find(key);
                    if (pit != fnParamNames.end()) {
                        it = pit;
                        emittedName = val;
                        break;
                    }
                }
            }
        }
        if (it == fnParamNames.end() && externalModules) {
            for (const auto& [qualKey, pnames] : externalModules->exportParamNames) {
                auto dot = qualKey.rfind('.');
                if (dot != std::string::npos && qualKey.substr(dot + 1) == n.name) {
                    auto eit = externalModules->exportToBeamFn.find(qualKey);
                    if (eit != externalModules->exportToBeamFn.end()) {
                        auto modName = qualKey.substr(0, dot);
                        auto ait = externalModules->nameToAtom.find(modName);
                        if (ait != externalModules->nameToAtom.end()) {
                            std::vector<Binding> binds;
                            std::vector<std::string> labels;
                            for (const auto& [label, _] : n.namedArgs) {
                                labels.push_back(label);
                            }
                            const auto placed =
                                placeArguments(pnames, labels, n.args.size() + bool(n.block));
                            std::vector<ExprPtr> slots(pnames.size());
                            for (size_t i = 0; i < n.namedArgs.size(); ++i) {
                                if (placed.labelSlots[i] != PlacedArguments::npos) {
                                    slots[placed.labelSlots[i]] =
                                        atomize(n.namedArgs[i].second, binds);
                                }
                            }
                            std::vector<ExprPtr> positional;
                            for (const auto& a : n.args) {
                                positional.push_back(atomize(a, binds));
                            }
                            if (n.block) {
                                positional.push_back(atomize(*n.block, binds));
                            }
                            for (size_t k = 0; k < positional.size(); ++k) {
                                if (placed.positionalSlots[k] != PlacedArguments::npos) {
                                    slots[placed.positionalSlots[k]] = std::move(positional[k]);
                                }
                            }
                            for (auto& s : slots) {
                                if (!s) {
                                    s = lit(LitKind::None, "none");
                                }
                            }
                            int ar = static_cast<int>(slots.size());
                            return wrapLets(
                                binds,
                                externalCallExpr(
                                    qualKey, ait->second, eit->second, ar, std::move(slots)));
                        }
                    }
                }
            }
        }
        if (it == fnParamNames.end()) {
            throw LowerError(diag::Code::NamedArgsUnknownFunction, {{"function", n.name}});
        }
        if (auto declared = fnAllParamNames.find(n.name); declared != fnAllParamNames.end()) {
            for (const auto& [label, _] : n.namedArgs) {
                if (!declared->second.count(label)) {
                    return unknownNamedArgument(n.name, label);
                }
            }
        }
        // The clause the checker chose for these labels.
        const auto* signature = hir->selectedSignatureOf(n);
        const auto* selected = signature ? signature->clause : nullptr;
        const auto pnames = clauseNames(selected, it->second);
        std::vector<Binding> binds;
        std::vector<std::string> labels;
        for (const auto& [label, _] : n.namedArgs) {
            labels.push_back(label);
        }
        const auto placed = placeArguments(pnames, labels, n.args.size() + bool(n.block));
        std::vector<ExprPtr> slots(pnames.size());
        for (size_t i = 0; i < n.namedArgs.size(); ++i) {
            if (placed.labelSlots[i] != PlacedArguments::npos) {
                slots[placed.labelSlots[i]] = atomize(n.namedArgs[i].second, binds);
            }
        }
        std::vector<ExprPtr> positional;
        for (const auto& a : n.args) {
            positional.push_back(atomize(a, binds));
        }
        if (n.block) {
            positional.push_back(atomize(*n.block, binds));
        }
        for (size_t k = 0; k < positional.size(); ++k) {
            if (placed.positionalSlots[k] != PlacedArguments::npos) {
                slots[placed.positionalSlots[k]] = std::move(positional[k]);
            }
        }
        fillDefaultSlots(it->first, slots, selected);
        auto ex = std::make_unique<Expr>();
        ex->node = localCall(emittedName, std::move(slots));
        return wrapLets(binds, std::move(ex));
    }
    std::vector<Binding> binds;
    // The testing DSL, as the checker decided it (names::TestBuiltin): calls
    // into kex_test, a block as a 0-arg fun. describe/it carry their own
    // source location as a third argument: an editor's test tree needs to
    // know which line a case is written on, and by the time this is a fun in
    // a .beam nothing else remembers (kexhq/kex#199). `assert` lowers to the
    // located form so a failure can name its line; kex_test:assert/1,2 remain
    // for callers with no location to give, the BEAM REPL among them. The
    // location is captured before atomize recurses, since lowering the
    // arguments moves `currentLoc` into them. before/after take an optional
    // :each/:all scope ahead of their block.
    const auto& target = hir->targetOf(n);
    if (const auto builtin = target.kind == hir::TargetKind::Builtin
                                 ? names::testBuiltinOf(target.owner)
                                 : std::nullopt) {
        const bool located =
            *builtin != names::TestBuiltin::Before && *builtin != names::TestBuiltin::After;
        auto where = located ? sourceLocationTuple() : ExprPtr{};
        std::vector<ExprPtr> args;
        for (const auto& arg : n.args) {
            args.push_back(atomize(arg, binds));
        }
        if (n.block) {
            args.push_back(atomize(*n.block, binds));
        }
        if (where) {
            args.push_back(std::move(where));
        }
        const auto arity = static_cast<int>(args.size());
        const std::string function = *builtin == names::TestBuiltin::Assert
                                         ? "assert_at"
                                         : std::string(names::testBuiltinName(*builtin));
        return wrapLets(binds, callE(runtime::kTests, function, arity, std::move(args)));
    }
    std::vector<ExprPtr> args;
    for (const auto& a : n.args) {
        args.push_back(atomize(a, binds));
    }
    const auto* selected = hir->selectedSignatureOf(n);
    // A trailing do-block is passed as the function's last argument.
    if (n.block) {
        args.push_back(atomize(*n.block, binds));
        if (selected && blockTakesNext(*selected, n.args.size())) {
            passOmittedArguments(args, selected);
        }
    } else if (passOmittedArguments(args, selected)) {
        // By name, the defaults are those of the first overload that has any.
    } else if (auto defaults = fnDefaults.find(n.name);
               defaults != fnDefaults.end() && args.size() < defaults->second.size() &&
               std::all_of(
                   defaults->second.begin() + static_cast<std::ptrdiff_t>(args.size()),
                   defaults->second.end(), [](const auto* value) { return value != nullptr; })) {
        args.resize(defaults->second.size());
        fillDefaultSlots(n.name, args);
    }
    // A `using` import files its defaults under the qualified name, and
    // they are written against the owning module's scope.
    if (const auto& key = calledKey; !n.block && !key.empty() && !(selected && selected->clause)) {
        if (auto defaults = fnDefaults.find(key);
            defaults != fnDefaults.end() && args.size() < defaults->second.size()) {
            args.resize(defaults->second.size());
            fillDefaultSlots(key, args);
        }
    }
    if (const auto requirements = fnTraitParams.find(selected ? selected->clause : nullptr);
        requirements != fnTraitParams.end()) {
        for (const auto& [index, trait] : requirements->second) {
            const ast::Expr* source = index < n.args.size() ? n.args[index].get() : nullptr;
            // A trait-typed parameter with a default may be omitted at the
            // call site, and then the dictionary comes from the default
            // value — the same expression the loop above passes as the
            // argument itself (kexhq/kex#175).
            if (const auto& param = selected->clause->params[index];
                !source && param.defaultValue && *param.defaultValue) {
                source = param.defaultValue->get();
            }
            if (!source) {
                throw LowerError(diag::Code::MissingDictionarySource, {{"trait", trait}});
            }
            args.push_back(atomize_ir(makeTraitDictionary(trait, *source), binds));
        }
    }
    auto ex = std::make_unique<Expr>();
    int arity = static_cast<int>(args.size());
    // A 0-arity function/constant holding a fun (e.g. `let inc = ~add(1)`)
    // called with args: evaluate the thunk, then apply the resulting fun.
    // `zeroArgFns`/`topLevelConstants` only ever collect from `prog.items`
    // directly — a top-level `let render = Template.html(...)` — so the
    // identical declaration one level down, inside `module M do ... end`,
    // was invisible here and fell through to an ordinary direct call at
    // its own (wrong) arity: `render(x)` inside the SAME module compiled
    // to `apply 'M.render'/1(X)`, and erlc rejected the module outright
    // since only `render/0` (the thunk itself) was ever emitted — a
    // dangling reference the interpreter never hit, since it resolves
    // calls dynamically rather than by declared arity (kexhq/rodolfo's
    // docs/kex-issues.md, follow-up on kexhq/kex#385). `moduleZeroArgFns`
    // is where a module-scoped 0-param declaration DOES get recorded;
    // walk the same innermost-first enclosing-module chain the bare
    // lookup a few lines up uses to find it under this call's own module.
    // A module member's EMITTED name can differ from its bare source
    // name (mangling), unlike a top-level one, which is always bare —
    // `moduleFunctions` has the emitted spelling actually safe to call.
    std::string zeroArgCallName = prefixSymbol(n.name);
    // The enclosing modules' own bindings first, innermost out: a
    // top-level `layout` answered `Views.layout(live)` inside `module
    // Views` while the walker called the module's own.
    bool zeroArgThunk = !subst.count(n.name) && ([&] {
        for (auto scope = currentModulePath; !scope.empty();) {
            if (moduleZeroArgFns.count(scope + "." + n.name)) {
                if (auto emitted = moduleFunctions.find(scope + "." + n.name);
                    emitted != moduleFunctions.end()) {
                    zeroArgCallName = emitted->second;
                }
                return true;
            }
            const auto dot = scope.rfind('.');
            if (dot == std::string::npos) {
                break;
            }
            scope.resize(dot);
        }
        return false;
    }() || zeroArgFns.count(n.name) || topLevelConstants.count(n.name));
    // Capitalized name = ADT constructor with a payload → tagged tuple.
    if (!n.name.empty() && kex::startsUppercase(n.name) && !zeroArgThunk) {
        ex->node = Construct{constructorTag(n, n.name), std::move(args)};
    } else if (zeroArgThunk && (!args.empty() || topLevelConstants.count(n.name))) {
        // A `let` constant holding a fun: `name(...)` resolves the
        // constant, then applies — including `thunk()` with NO args (the
        // walker looks the identifier up and applies the lambda once).
        // A real 0-arity FUNCTION `f()` stays a plain call below: its
        // result is returned as-is, never auto-applied.
        auto thunk = std::make_unique<Expr>();
        thunk->node = localCall(zeroArgCallName, {});
        ex->node = CallIndirect{std::move(thunk), std::move(args), false};
    } else if (zeroArgThunk) {
        ex->node = localCall(zeroArgCallName, {});
    }
    // A lexical binding (a `block` parameter, or any local holding a
    // callable) outranks a `using` import of the same name too, not just
    // the flat knownFns set below: innermost wins, as it does for every
    // other local. Ahead of the imported function because the reverse order
    // silently discarded the binding and called the import instead —
    // `let render = Template.html(...)` calling `render(x)` compiled to
    // a call to the `using Template`-imported `Template.render/2`
    // instead of applying the local, and erlc rejected the resulting
    // arity mismatch (kexhq/kex#362). Same fix shape as the knownFns
    // case below (kexhq/kex#289); kept as its own check because
    // the imported function must still outrank knownFns once no local
    // shadows it, and `CallIndirect` (not `localCall`) is how a runtime value is
    // applied.
    else if (subst.count(n.name)) {
        ex->node = CallIndirect{var(currentName(n.name)), std::move(args), false};
    }
    // The module function the checker bound the name to (a `using` import
    // of this lexical scope, or the module's own) outranks the flat knownFns
    // set. That set spans the whole merged program and carries every
    // module's `make` functions under their bare names, so `post` in main
    // after `using Rodolfo` lowered to a nonexistent local `post/2` (or,
    // when a colliding function happens to exist at the same arity, to
    // that function) although the tree-walker honours the import. The
    // receiver path already lets the source import win over identically
    // named prelude functions; see lowerDotCall.
    // An overload no value can tell from its siblings, which the checker
    // selected: its own function (kexhq/kex#1409). Through the whole
    // function, the first such overload answered every call.
    else if (auto overload = selectedOverloadSymbol(n); !overload.empty()) {
        const auto whole = ownModuleFunction != moduleFunctions.end() ? ownModuleFunction->second
                                                                      : prefixSymbol(n.name);
        if (callNeedsContext(whole, arity)) {
            args.push_back(currentContext());
        }
        ex->node = Call{"", overload, static_cast<int>(args.size()), std::move(args), false};
    } else if (ownModuleFunction != moduleFunctions.end()) {
        ex->node = localCall(ownModuleFunction->second, std::move(args));
    }
    // A bare call inside a `make` block naming one of its own functions.
    // The receiver is implicit at the call site exactly as it is in the
    // definition, so `decorate(@name)` means `this.decorate(name)` — which
    // is what lets a dot call a sibling, or itself recursively, without
    // spelling `this.` (rodolfo docs/kex-issues.md #13, kexhq/kex#281).
    //
    // The checker decides it (TypeChecker::ownFunctionOnThis): by name and
    // arity here, a type with `shown()` and `shown(suffix)` sent
    // `shown("!")` to the first, with the String as its receiver.
    else if (hir->targetOf(n).onThis && subst.count("this")) {
        // A trailing defaulted parameter left out arrives as the sentinel,
        // which the definition replaces with its default: `tick()` for
        // `tick(by: Integer = 1)` (kexhq/kex#790).
        if (const auto* signature = hir->selectedSignatureOf(n);
            signature && signature->clause && !n.block) {
            const auto& params = signature->clause->params;
            for (size_t i = args.size(); i < params.size(); ++i) {
                args.push_back(
                    params[i].defaultValue ? defaultArgument() : lit(LitKind::None, "none"));
            }
        }
        args.insert(args.begin(), var(currentName("this")));
        ex->node = localCall(n.name, std::move(args));
    }
    // knownFns is checked last among the name-based fallbacks: the local
    // binding and `using`-import checks above already outrank it
    // (kexhq/kex#289, kexhq/kex#362).
    else if (knownFns.count(n.name)) {
        ex->node = prefixCall(n.name, std::move(args));
    } else if (auto external = externalPrefixCall(n.name, arity); !external.empty()) {
        // UFCS runs both ways: `xs.length` and `length(xs)` are the same
        // call, and the walker resolves the prefix spelling against the
        // prelude just as it does the receiver spelling. Nothing here had
        // done that, so `map(admin, &.upperCase)` — examples/ufcs.kex's
        // own demonstration of the equivalence — died with "Undefined
        // function: map" on BEAM. A foul one takes the context, as it does
        // called on its receiver: `title(box)` for `make Box do foul title`
        // in another module was `undef` (kexhq/kex#1443).
        return wrapLets(binds, callE(external, n.name, arity, std::move(args)));
    } else {
        return wrapLets(binds, runtimeError("undefined function: " + n.name));
    }
    return wrapLets(binds, std::move(ex));
}

auto Lowering::makeTraitDictionary(const std::string& trait, const ast::Expr& value) -> ExprPtr {
    return makeTraitDictionaryFor(trait, hir->dictionaryTypeOf(value));
}

// The dictionary itself, for an already-resolved receiver type. An empty
// `concreteType` means "not known here" and yields the provider's generic
// dispatcher for every function, which routes on the runtime tag.
auto Lowering::makeTraitDictionaryFor(const std::string& trait, const std::string& concreteType)
    -> ExprPtr {
    auto contract = traitFunctions.find(trait);
    if (contract == traitFunctions.end()) {
        throw LowerError(diag::Code::UnknownTraitDictionary, {{"trait", trait}});
    }
    std::vector<ExprPtr> slots;
    std::vector<Binding> dictionaryBindings;
    for (const auto& required : contract->second) {
        std::string module;
        std::string function = required.name;
        // Whether the provider was chosen from the external receiver
        // functions and takes no capability context: then its function is
        // exactly `module:function/arity`.
        bool plainProvider = false;
        // Another unit may implement the trait for a type this one never
        // sees: which function answers is found from the value.
        bool byRuntimeType = false;
        const auto owners = makeFunctionOwners.find(required.name);
        const bool localOwnsType =
            owners != makeFunctionOwners.end() &&
            std::find(owners->second.begin(), owners->second.end(), concreteType) !=
                owners->second.end();
        const bool localDispatcher =
            owners != makeFunctionOwners.end() && !owners->second.empty() &&
            localFunctionArities.count(required.name + "/" + std::to_string(required.arity)) > 0;
        if (concreteType.empty() && localDispatcher) {
            // Type not known here, and a make block in this module
            // implements the function: its dispatcher routes on the runtime
            // tag and falls back to the provider's, so it answers for every
            // value. The provider's alone never reaches this module's
            // types: `IO.printLine(total(a, b))` printed a bare record on
            // BEAM, where the walker used the record's `showValue`.
        } else if (
            localOwnsType &&
            localFunctionArities.count(required.name + "/" + std::to_string(required.arity))) {
            if (collidingFunctions.count(required.name) && !concreteType.empty()) {
                function = mangleReceiverImplementation(required.name, concreteType);
            }
        } else if (auto ownerModule = localTypeModules.find(concreteType);
                   ownerModule != localTypeModules.end()) {
            // A source module compiled in this same unit is not in the
            // external KexI registry yet, so target its companion's
            // runtime dispatcher directly.
            module = names::moduleAtom(ownerModule->second);
            function = required.name;
        } else if (externalModules) {
            auto candidates = externalModules->receiverFunctions.find(required.name);
            if (candidates != externalModules->receiverFunctions.end()) {
                auto selected = std::find_if(
                    candidates->second.begin(), candidates->second.end(),
                    [&](const auto& candidate) {
                        return candidate.beamArity == required.arity && !concreteType.empty() &&
                               candidate.receiverType == concreteType;
                    });
                // No implementation for THIS receiver type: take the
                // provider's DISPATCHER (`showValue/1`), not whichever
                // implementation happens to come first. The dispatcher
                // routes on the runtime tag and ends at the trait default,
                // so it answers for every receiver — including one whose
                // type is not known here, which is exactly when this path
                // runs. Picking an implementation instead made
                // `IO.printLine(Just(50))` print `Just(50)` on BEAM and
                // `50` on the walker, because the dictionary was pinned to
                // `showValue/Showable` and never reached the Optional
                // implementation the prelude had just gained.
                if (selected == candidates->second.end()) {
                    // The prelude's own when it has one: a companion can
                    // hold a copy of the same dispatcher (lowerModules files
                    // a name several modules share under the first of
                    // them), and taking it made showing any value load
                    // `Kex.Period` to call `'Kex.Period':showValue`.
                    const auto isDispatcher = [&](const auto& candidate) {
                        return candidate.beamArity == required.arity &&
                               candidate.beamFunction == required.name;
                    };
                    auto dispatcher = std::find_if(
                        candidates->second.begin(), candidates->second.end(),
                        [&](const auto& candidate) {
                            return isDispatcher(candidate) &&
                                   candidate.moduleAtom == names::kPreludeModule;
                        });
                    if (dispatcher == candidates->second.end()) {
                        dispatcher = std::find_if(
                            candidates->second.begin(), candidates->second.end(), isDispatcher);
                    }
                    if (dispatcher != candidates->second.end()) {
                        selected = dispatcher;
                    } else {
                        selected = std::find_if(
                            candidates->second.begin(), candidates->second.end(),
                            [&](const auto& candidate) {
                                return candidate.beamArity == required.arity;
                            });
                        // One type's implementation is no answer for a type
                        // not known here.
                        if (concreteType.empty() && selected != candidates->second.end() &&
                            selected->compiledApart) {
                            selected = candidates->second.end();
                        }
                    }
                }
                if (selected != candidates->second.end()) {
                    module = selected->moduleAtom;
                    function = selected->beamFunction;
                    plainProvider = !selected->isFoul && selected->beamArity == required.arity;
                }
            }
        }
        // A trait declared and implemented in THIS file has no external
        // provider to name, so the generic dictionary (empty
        // `concreteType`) has to point at the local function — which is
        // this module's own dispatcher for the function, exactly the generic
        // answer wanted. Without it no generic dictionary could be built
        // for a local trait at all, so `makeDictionaryWrapper` skipped the
        // source-arity wrapper and `~printShape` referenced a
        // `printShape/1` that did not exist — erlc rejected the whole
        // module (examples/trait-constraint.kex).
        const bool localAnswers =
            localOwnsType ||
            localFunctionArities.count(required.name + "/" + std::to_string(required.arity)) > 0;
        if (module.empty() && !localAnswers && concreteType.empty() && !lowersPrelude) {
            byRuntimeType = true;
        } else if (module.empty() && !localAnswers) {
            throw LowerError(
                diag::Code::NoTraitImplementation,
                {{"trait", trait}, {"function", required.name}, {"type", concreteType}});
        }
        // A function of another module is a reference to its function, not a
        // fun forwarding to it: `erlang:make_fun` with constant arguments is
        // a literal to erlc, so a dictionary of them is one constant tuple
        // instead of a fun and a tuple built at every call (kexhq/kex#663).
        // Both call the module's current code, as an external call does.
        // Only the prelude's, and only one taking no capability context
        // (`printLine` does, appended later): it exports each such function
        // under the name given here. A call into another module may still be rerouted to its
        // real provider (lowerModules), which a reference by name would miss:
        // `'Kex.Net.Socket':close/1` is answered by a dispatcher elsewhere.
        if (module == names::kPreludeModule && plainProvider) {
            std::vector<ExprPtr> reference;
            reference.push_back(lit(LitKind::Atom, module));
            reference.push_back(lit(LitKind::Atom, function));
            reference.push_back(litInt(required.arity));
            slots.push_back(atomize_ir(
                callE(primitives::kModule, primitives::kFunctionNamed, 3, std::move(reference)),
                dictionaryBindings));
            continue;
        }
        Lambda lambda;
        std::vector<ExprPtr> callArgs;
        for (int i = 0; i < required.arity; ++i) {
            auto param = fresh("DictArg");
            lambda.params.push_back(param);
            callArgs.push_back(var(param));
        }
        // A local implementation can be foul (`foul emit(x)` answering the
        // trait's `emit`), so it is reached as every local call is: with
        // the context of the function building the dictionary appended.
        // A bare `emit/2` named no function of the module, and the IR
        // verifier refused it (kexhq/kex#635).
        if (byRuntimeType) {
            auto receiver = std::move(callArgs.front());
            callArgs.erase(callArgs.begin());
            lambda.body = callByRuntimeType(
                std::move(receiver), required.name, std::move(callArgs), "", currentContext());
        } else {
            lambda.body = module.empty()
                              ? localCallExpr(function, std::move(callArgs))
                              : callE(module, function, required.arity, std::move(callArgs));
        }
        auto slot = std::make_unique<Expr>();
        slot->node = std::move(lambda);
        slots.push_back(atomize_ir(std::move(slot), dictionaryBindings));
    }
    auto dictionary = std::make_unique<Expr>();
    dictionary->node = MakeTuple{std::move(slots)};
    return wrapLets(dictionaryBindings, std::move(dictionary));
}

// A trait-typed parameter is compiled as TWO backend arguments: the value
// and a dictionary the CALL SITE builds from the argument's static type.
// `IO.printLine(msg: Showable)` is therefore `printLine`/2 on BEAM and
// there is no `printLine`/1 at all — so every call site that cannot name
// the argument's type emits an `undef`. Two shapes reach that state and
// neither is a mistake at the source level:
//
//   - a `~Module.fn` capture, which has no argument to inspect yet, and
//   - a call whose argument type is genuinely unknown here, e.g. the
//     return of a cross-file function the checker could not infer
//     (spec/crossfile_using.kex's recursive `Utils.Strings.repeat`).
//
// So the definition also publishes the SOURCE arity, filling each
// dictionary with the provider's generic dispatcher — exactly what the
// call site emits when it knows nothing about the type. Dispatch stays
// identical; only the place the dictionary is built moves.
auto Lowering::makeDictionaryWrapper(const FunDef& def) -> std::optional<FunDef> {
    if (def.dictionaryTraits.empty()) {
        return std::nullopt;
    }
    const int contextSlots = def.hasCapabilityContext ? 1 : 0;
    const int wrapped = def.arity - static_cast<int>(def.dictionaryTraits.size()) - contextSlots;
    if (wrapped < 0) {
        return std::nullopt;
    }
    std::vector<ExprPtr> args;
    std::vector<std::string> params;
    for (int i = 0; i < wrapped; ++i) {
        params.push_back(fresh("Fwd"));
        args.push_back(var(params.back()));
    }
    // The context stays LAST, after the dictionaries the wrapper builds,
    // so the wrapped function receives (args..., dictionaries..., context)
    // — the order its own parameters were emitted in. The wrapper takes
    // the context as its own trailing parameter and passes it through, and
    // a dictionary slot naming a foul implementation hands it on too.
    const auto contextParam = def.hasCapabilityContext ? fresh("FwdCtx") : std::string{};
    const auto savedContext = std::exchange(currentContextVar, contextParam);
    std::vector<Binding> binds;
    for (const auto& trait : def.dictionaryTraits) {
        // A trait whose dictionary cannot be built without a concrete type
        // has no generic answer to give; leave that arity undefined rather
        // than emit a call to a function that does not exist.
        ExprPtr dictionary;
        try {
            dictionary = makeTraitDictionaryFor(trait, "");
        } catch (const LowerError&) {
            currentContextVar = savedContext;
            return std::nullopt;
        }
        auto name = fresh("FwdDict");
        binds.push_back({name, std::move(dictionary)});
        args.push_back(var(name));
    }
    currentContextVar = savedContext;
    if (def.hasCapabilityContext) {
        params.push_back(contextParam);
        args.push_back(var(contextParam));
    }
    FunDef wrapper;
    wrapper.name = def.name;
    wrapper.arity = wrapped + contextSlots;
    wrapper.exported = def.exported;
    wrapper.hasCapabilityContext = def.hasCapabilityContext;
    FunClause clause;
    for (const auto& name : params) {
        auto pat = std::make_unique<Pattern>();
        pat->kind = PatKind::Var;
        pat->name = name;
        clause.params.push_back(std::move(pat));
    }
    clause.body = wrapLets(binds, callE("", def.name, def.arity, std::move(args)));
    wrapper.clauses.push_back(std::move(clause));
    return wrapper;
}

// A module path `A.B.C` (nested modules, encoded by the parser as a chain
// of DotCall nodes with no args) flattened to the qualified name
// ["A","B","C"], or empty if the receiver isn't a pure uppercase path.
auto Lowering::modulePath(const ast::Expr& e, std::vector<std::string>& out) -> bool {
    if (auto* uid = std::get_if<ast::UpperIdentifier>(&e.kind)) {
        out.push_back(uid->name);
        return true;
    }
    if (auto* mc = std::get_if<ast::DotCall>(&e.kind)) {
        if (!mc->args.empty() || !mc->namedArgs.empty() || mc->block) {
            return false;
        }
        if (!mc->name.empty() && kex::startsUppercase(mc->name)) {
            if (!modulePath(*mc->receiver, out)) {
                return false;
            }
            out.push_back(mc->name);
            return true;
        }
    }
    return false;
}

auto Lowering::lowerDotCall(const ast::DotCall& n) -> ExprPtr {
    if (const auto* types = hir->typeArgumentsOf(n); types && m_passingTypesFor != &n) {
        const auto* outer = std::exchange(m_passingTypesFor, &n);
        auto lowered = lowerDotCall(n);
        m_passingTypesFor = outer;
        appendTypeArguments(lowered, *types);
        return lowered;
    }
    // `X.module.supported?` folds there (#856), before any field read.
    if (const auto* literal = n.receiver ? std::get_if<ast::DotCall>(&n.receiver->kind) : nullptr;
        literal && literal->name == names::kModuleMember && n.name == "supported?" &&
        n.args.empty() && !n.block) {
        if (auto folded = foldModuleCall(n)) {
            return folded;
        }
    }
    // `App.Models.User` as a value is that type's token, the same atom a
    // bare `User` is (kexhq/kex#509): what `select(as: App.Models.User)`
    // passes and `Type.of` reads. Sum types are registered by bare name.
    if (n.receiver && n.args.empty() && n.namedArgs.empty() && !n.block && !n.mutating &&
        !n.name.empty() && kex::startsUppercase(n.name)) {
        std::vector<std::string> path;
        if (modulePath(*n.receiver, path)) {
            std::string qualified;
            for (const auto& segment : path) {
                qualified += segment + ".";
            }
            qualified += n.name;
            // A record's token is its qualified tag, as for the bare name
            // (`Complex.Complex.fromNumber(3)` passes 'Complex.Complex',
            // kexhq/kex#1492).
            // `Shapes.Leaf` of `type Leaf = | Leaf` is the constructor.
            if (hir->targetOf(n).kind != hir::TargetKind::Constructor &&
                (records.count(qualified) || adtLayouts.count(n.name))) {
                auto ex = std::make_unique<Expr>();
                ex->node = Construct{records.count(qualified) ? qualified : n.name, {}};
                return ex;
            }
        }
    }
    // A record field wins over a same-named function even when a block's
    // receiver type was not known to the checker. Keep UFCS as the lazy
    // fallback for values that do not declare this field (#476).
    if (!n.receiver || n.parenthesized || n.mutating || !n.args.empty() || !n.namedArgs.empty() ||
        n.block || !fieldAccessors.count(n.name)) {
        return lowerDotCallImpl(n);
    }
    std::vector<std::string> path;
    if (modulePath(*n.receiver, path)) {
        return lowerDotCallImpl(n);
    }
    if (auto field = staticFieldRead(n)) {
        return field;
    }
    // The checker proved the receiver is a type whose own function this call
    // runs (`30.second` is `second/Integer`, though `Time` has a field
    // `second`): no field read. An erased receiver keeps the test.
    if (const auto* resolved = hir->resolvedTargetOf(n);
        resolved && !resolved->staticReceiverHead.empty()) {
        return lowerDotCallImpl(n);
    }
    // So is a `This` in a trait's default copied into `make T`, where T has
    // no such field (implementorTraitCall).
    if (const auto& slots = fieldAccessors.at(n.name);
        std::none_of(slots.begin(), slots.end(), [&](const auto& slot) {
            return slot.record == currentMakeType;
        })) {
        if (auto call = implementorTraitCall(n)) {
            return call;
        }
    }

    auto receiver = lower(n.receiver);
    const auto name = fresh("FieldReceiver");
    loweredReceivers[n.receiver.get()] = name;
    auto fallback = lowerDotCallImpl(n);
    loweredReceivers.erase(n.receiver.get());

    Match match;
    match.subjects.push_back(var(name));
    for (const auto& slot : fieldAccessors.at(n.name)) {
        MatchClause clause;
        auto value = std::make_unique<Pattern>();
        value->kind = PatKind::Var;
        value->name = fresh("FieldValue");
        clause.guard = recordGuard(slot, var(value->name));
        clause.patterns.push_back(std::move(value));
        clause.body = fieldGet(var(name), slot.position);
        match.clauses.push_back(std::move(clause));
    }
    MatchClause otherwise;
    auto wildcard = std::make_unique<Pattern>();
    wildcard->kind = PatKind::Wild;
    otherwise.patterns.push_back(std::move(wildcard));
    otherwise.body = std::move(fallback);
    match.clauses.push_back(std::move(otherwise));
    auto result = std::make_unique<Expr>();
    result->node = std::move(match);
    return makeLet(name, std::move(receiver), std::move(result));
}

} // namespace kex::ir

namespace kex::ir {

auto Lowering::typeArgumentExpr(const semantic::TypeArgument& argument) -> ExprPtr {
    if (!argument.via.empty()) {
        if (const auto passed = typeParameterVars.find(argument.via);
            passed != typeParameterVars.end()) {
            return var(passed->second);
        }
    }
    if (!argument.type) {
        return lit(LitKind::Atom, "undefined");
    }
    return lit(LitKind::Atom, semantic::passedTypeName(argument.type));
}

} // namespace kex::ir

namespace kex::ir {

auto Lowering::appendTypeArguments(
    ExprPtr& lowered, const std::vector<semantic::TypeArgument>& types) -> void {
    Expr* at = lowered.get();
    while (at) {
        if (auto* let = std::get_if<Let>(&at->node)) {
            at = let->body.get();
            continue;
        }
        if (auto* call = std::get_if<Call>(&at->node)) {
            // The implicit arguments keep one order, a definition's and a
            // call's alike: the explicit ones, trait dictionaries, the types,
            // then the capability context (lowerFunctionGroup). localCall has
            // appended the context already, so the types go in front of it.
            const auto explicitCount = call->args.size();
            const bool hasContext =
                call->module.empty() && explicitCount > 0 &&
                callNeedsContext(call->name, static_cast<int>(explicitCount) - 1);
            auto position = hasContext ? call->args.end() - 1 : call->args.end();
            for (const auto& argument : types) {
                position = call->args.insert(position, typeArgumentExpr(argument)) + 1;
            }
            // A call into another unit may already carry its interface's arity.
            call->arity = static_cast<int>(call->args.size());
        } else if (auto* indirect = std::get_if<CallIndirect>(&at->node)) {
            for (const auto& argument : types) {
                indirect->args.push_back(typeArgumentExpr(argument));
            }
        }
        return;
    }
}

} // namespace kex::ir
