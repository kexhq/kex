// The function and program parts of Lowering, out of line (see lowering.hxx).
#include "lowering.hxx"
#include "../ast/function_groups.hxx"
#include "../common/signature_params.hxx"
#include <algorithm>

namespace kex::ir {

// A single param → an IR pattern (var name or a destructuring pattern).
// A parameter with no type written, here or on a signature line, takes
// whatever each call passes: `let bumped(v) = v + 1` adds to an Integer and
// to a Float. The checker types the clause's body for one of them (`v + 1`
// an Integer, for the literal), which another call contradicts, so nothing
// it proved there may change the code. `_` reads nothing; a receiver pattern
// (`@Just(x)`) is of the type being made.
auto Lowering::typesHoldThroughout(const ast::FunctionClause& clause) -> bool {
    return std::all_of(clause.params.begin(), clause.params.end(), [](const ast::Param& p) {
        return dispatchParamType(p) || (p.name && names::isWildcard(*p.name)) ||
               (p.pattern && *p.pattern &&
                std::holds_alternative<ast::ThisPattern>((*p.pattern)->kind));
    });
}

auto Lowering::forgetProven(Pattern& p) -> void {
    p.proven = {};
    for (auto& a : p.args) {
        if (a) {
            forgetProven(*a);
        }
    }
    if (p.rest) {
        forgetProven(*p.rest);
    }
}

auto Lowering::noteClauseTypes(
    const ast::FunctionDef& function,
    const ast::FunctionClause& clause,
    std::size_t receivers,
    FunClause& lowered) const -> void {
    const auto* types = trustsTypes && hir ? hir->clauseTypesOf(clause) : nullptr;
    if (!types || types->params.size() != clause.params.size()) {
        return;
    }
    for (std::size_t i = 0; i < clause.params.size(); ++i) {
        // One left out arrives as a placeholder (lowerParam). A type written
        // for a parameter is matched against the value that stands for one. A
        // receiver may be the type itself, called as `Parser.parse(text)`.
        const auto& param = clause.params[i];
        const auto* pattern = param.pattern ? param.pattern->get() : nullptr;
        if (param.defaultValue ||
            (pattern && (std::holds_alternative<ast::ThisPattern>(pattern->kind) ||
                         !hir->typeSelectorOf(*pattern).empty()))) {
            continue;
        }
        lowered.params[receivers + i]->proven.type = typeOfValue(types->params[i]);
    }
    // A slot returns what it leaves with (lowerSlotClause).
    if (!function.isSlot && function.hook == ast::ServingHook::None) {
        lowered.result = typeOfValue(types->result);
    }
}

auto Lowering::lowerParam(const ast::Param& p) -> PatternPtr {
    // A `_` parameter is a wildcard, like an unnamed one: as a variable,
    // two of them (`let seventh(_: Integer, _: Integer)`) were a
    // duplicate `_` in the clause head and erlc refused the module.
    if (p.name && !names::isWildcard(*p.name)) {
        auto pat = std::make_unique<Pattern>();
        pat->kind = PatKind::Var;
        pat->name = *p.name;
        // One left out arrives as a placeholder, its default put in by the
        // body: the type holds only after that.
        if (!p.defaultValue) {
            pat->proven = provenOf(hir ? hir->parameterTypeOf(p) : nullptr);
        }
        subst[*p.name] = *p.name;
        return pat;
    }
    if (p.pattern) {
        if (auto selector = typeNameParameter(**p.pattern)) {
            return selector;
        }
    }
    if (p.pattern) {
        return lowerPattern(*p.pattern);
    }
    auto w = std::make_unique<Pattern>();
    w->kind = PatKind::Wild;
    return w;
}

// A parameter written as a type name (`let to(value, String)`) takes that
// type as a value, which is its `Type` record `{'Type', Name, Args, Pure}`:
// the pattern matches the record's name. Which parameters are, and the name
// each matches, the checker decided (typeSelectorParameter): a module's own
// type is named by its identity, so `make Integer do let to(Rational)` in
// `module Rational` matches `Rational.Rational`, not the `Rational` written.
auto Lowering::typeNameParameter(const ast::Pattern& p) -> PatternPtr {
    auto name = hir->typeSelectorOf(p);
    if (name.empty()) {
        return nullptr;
    }
    auto record = std::make_unique<Pattern>();
    record->kind = PatKind::Construct;
    record->tag = kex::names::kTypeRecord;
    auto text = std::make_unique<Pattern>();
    text->kind = PatKind::Lit;
    text->litKind = LitKind::String;
    text->litText = std::move(name);
    record->args.push_back(std::move(text));
    for (int field = 0; field < 2; ++field) {
        record->args.push_back(wildPat());
    }
    return record;
}

// Can `typeGuard` actually tell this written type apart at runtime? A
// record tag, an ADT, a primitive with a guard BIF, or a structural form
// can; a type variable, a trait or an unconstrained name cannot, and
// guarding on one would emit a tag comparison nothing satisfies.
auto Lowering::discriminatingType(const std::string& written) const -> bool {
    const auto test = typeTestOf(written);
    if (test.form == semantic::TypeForm::Any) {
        return false;
    }
    if (test.form != semantic::TypeForm::Named) {
        return true;
    }
    if (primTypeTests().count(test.name) || test.name == "Char") {
        return true;
    }
    if (records.count(test.identity)) {
        return true;
    }
    // An ADT TYPE discriminates through `adtGuard`, which tests each of
    // its variant tags — the nullary ones as bare atoms. Before that
    // existed, typeGuard's tagged fallback asked `element(1, V)`, which no
    // atom satisfies, so guarding on an ADT rejected every call and such a
    // clause had to be left unguarded. That is how a free function
    // overloaded on two ADTs answered from its first clause on BEAM while
    // the walker dispatched it (docs/issue-free-function-overloads.md).
    if (auto tags = typeVariantTags.find(test.identity); tags != typeVariantTags.end()) {
        return !tags->second.empty();
    }
    if (auto tags = externalTypeVariants.find(test.identity); tags != externalTypeVariants.end()) {
        return !tags->second.empty();
    }
    // A type a module declares is tagged with its identity.
    return localTypeModules.count(test.name) > 0 || test.identity != test.name;
}

// Lower a group of same-name FunctionDefs (Kex writes multi-clause
// functions as separate `let` declarations) into one multi-clause FunDef.
// implicitThisName: when non-empty, a receiver param of that name is
// prepended to every clause (make-block functions: `this`).
auto Lowering::lowerFunctionGroup(
    const std::vector<const ast::FunctionDef*>& group,
    const std::string& implicitThisName,
    const std::string& nameOverride) -> FunDef {
    FunDef def;
    def.name = nameOverride.empty() ? group[0]->name : nameOverride;
    // The clause that says what the function takes: of one overload, a typed one.
    const auto* lead = group[0]->clauses.empty() ? nullptr : &group[0]->clauses[0];
    if (clauseFilter && !clauseFilter->empty()) {
        const auto typed = std::ranges::find_if(*clauseFilter, [&](const auto* clause) {
            return std::ranges::any_of(
                clause->params, [&](const ast::Param& param) { return hir->takesTrait(param); });
        });
        lead = typed == clauseFilter->end() ? clauseFilter->front() : *typed;
    }
    int explicitArity = lead ? static_cast<int>(lead->params.size()) : 0;
    auto traitNameOf = [&](const ast::Param& param) { return hir->parameterTraitOf(param); };
    // Every hidden parameter after the explicit ones, in the one order a
    // definition and a call share (§12 step 7): trait dictionaries, the
    // types, then the capability context.
    std::vector<ImplicitParameter> implicits;
    if (lead) {
        const auto& params = lead->params;
        for (std::size_t index = 0; index < params.size(); ++index) {
            if (auto trait = traitNameOf(params[index]); !trait.empty()) {
                implicits.push_back({ImplicitParameter::Kind::Dictionary, trait, index});
                def.dictionaryTraits.push_back(trait);
            }
        }
    }
    // `make Shape do` inside `module Geo` targets the trait `Geo.Shape`.
    const auto makeTrait =
        implicitThisName.empty() ? std::string{} : hir->makeTargetTraitOf(*group[0]);
    const bool implicitThisDictionary =
        !makeTrait.empty() &&
        std::none_of(
            traitFunctions.at(makeTrait).begin(), traitFunctions.at(makeTrait).end(),
            [&](const auto& required) { return required.name == group[0]->name; });
    if (implicitThisDictionary) {
        implicits.push_back({ImplicitParameter::Kind::ReceiverDictionary, makeTrait});
        def.dictionaryTraits.push_back(makeTrait);
    }
    // Overloads of a name must share purity, so the group's first clause
    // decides. A capability's OWN members are excluded: they are the
    // default implementation, and giving them a context would change
    // 'Clock.now'/0 into /1 and break the very fallback dispatch uses.
    const bool foulDef = !group.empty() && group[0]->isFoul;
    // A capability's own members are foul like any others and take the
    // context too. Excluding them made their arity disagree with every
    // threaded caller — the substitution dispatch passes the context
    // through as well (kexhq/kex#181).
    const bool wantsContext = threadsCapabilities() && foulDef;
    for (const auto& letter : hir->typeParametersOf(*group[0])) {
        implicits.push_back({ImplicitParameter::Kind::Type, letter});
    }
    if (wantsContext) {
        implicits.push_back({ImplicitParameter::Kind::Context});
    }
    def.arity =
        explicitArity + (implicitThisName.empty() ? 0 : 1) + static_cast<int>(implicits.size());
    def.hasCapabilityContext = wantsContext;
    auto savedModulePath = currentModulePath;
    auto savedTraitDictionaries = traitDictionaries;
    auto savedTypeParameterVars = typeParameterVars;
    auto savedFunctionSymbol = currentFunctionSymbol;
    currentFunctionSymbol = def.name;
    // Do the clauses in this group differ in their declared parameter
    // types? Only then is a guard wanted — a plain multi-clause function
    // discriminates with patterns and must be left alone.
    // A NAMED record-destructure param (`JSON { status, body }`) discards
    // its own tag at the Core Erlang pattern level — it becomes a plain
    // Var (see the record-pattern special case in the clause loop below)
    // because a record's fields are read by name, not position, so no
    // single structural pattern can express it. That makes it invisible
    // to Core Erlang's own dispatch, unlike a constructor pattern like
    // `@Equal` (a real tagged-tuple pattern needing no guard at all) —
    // so unlike those, it NEEDS the same runtime type guard a plain
    // `reply: JSON` parameter would get. An ANONYMOUS record pattern
    // (`{ status, body }`, no type name) stays excluded: it matches any
    // record with those fields, which is structural, not a single tag.
    auto namedRecordPatternType = [](const ast::Param& p) -> std::string {
        if (p.name || !p.pattern) {
            return "";
        }
        if (auto* rp = std::get_if<ast::RecordPattern>(&(*p.pattern)->kind)) {
            return rp->typeName;
        }
        return "";
    };
    const bool overloadedByParamType = [&] {
        // Clauses, not declarations: overloads folded into one function
        // (kexhq/kex#262) arrive as a single FunctionDef.
        std::size_t clauses = 0;
        for (const auto* fn : group) {
            clauses += fn->clauses.size();
        }
        if (clauses < 2) {
            return false;
        }
        std::vector<std::string> signature;
        bool differs = false;
        for (const auto* fn : group) {
            for (const auto& clause : fn->clauses) {
                std::vector<std::string> current;
                for (const auto& p : clause.params) {
                    if (auto rpType = namedRecordPatternType(p); !rpType.empty()) {
                        current.push_back(rpType);
                        continue;
                    }
                    // A group that already discriminates with PATTERNS
                    // needs no guard, and adding one breaks it: Ordering's
                    // `combine(@Equal, other: Ordering)` / `combine(@Less,
                    // _)` differ in their declared types only because the
                    // later clauses spell their second parameter `_`.
                    // Guarding the first then rejected `Equal.combine(Less)`
                    // and the whole clause set fell through to
                    // function_clause.
                    const auto* declared = dispatchParamType(p);
                    if (!p.name || !declared) {
                        return false;
                    }
                    current.push_back(hir->annotationSpelling(*declared));
                }
                if (signature.empty()) {
                    signature = current;
                } else if (signature != current) {
                    differs = true;
                }
            }
        }
        return differs;
    }();
    for (const auto* fn : group) {
        for (const auto& clause : fn->clauses) {
            if (clauseFilter && std::find(clauseFilter->begin(), clauseFilter->end(), &clause) ==
                                    clauseFilter->end()) {
                continue;
            }
            subst.clear(); // fresh scope per clause
            traitDictionaries = savedTraitDictionaries;
            trustsTypes = typesHoldThroughout(clause);
            FunClause fc;
            if (!implicitThisName.empty()) {
                subst[implicitThisName] = implicitThisName;
                // The make-local `new` begins as a reference copy of the
                // receiver. It emits no binding or runtime check; only a
                // later field assignment creates a fresh record value.
                subst["new"] = implicitThisName;
                immutableBindings.erase("new");
                auto pat = std::make_unique<Pattern>();
                pat->kind = PatKind::Var;
                pat->name = implicitThisName;
                fc.params.push_back(std::move(pat));
            }
            // A record-destructure or range receiver param can't be a
            // structural Core Erlang pattern (fields are read by NAME, not
            // position, and a range is a materialized list) — bind it to a
            // fresh var and prepend field/element bindings to the body.
            std::vector<std::pair<std::string, ExprPtr>> prefix;
            std::vector<std::pair<std::string, const ast::RecordPattern*>> recordPatterns;
            // (writtenType, freshVarName) for each NAMED record-pattern
            // param — the guard-generation step below tests these
            // against the fresh var substituted for the pattern, since
            // there is no `p.name` to test against directly.
            std::vector<std::pair<std::string, std::string>> recordDispatchTargets;
            // The tests of params matched by more than their type: range
            // patterns with literal bounds, record patterns with a literal (or
            // other refutable) field. A failed one moves on to the next clause.
            std::vector<ExprPtr> patternTests;
            // A make function whose receiver is matched by its shape
            // (`let handle({ routes }, request)`, `let f(@B(n))`) still has
            // `this` in the body, and a bare call to a sibling passes it
            // along: bind it to the variable the receiver landed in, or the
            // body named an unbound variable on BEAM (kexhq/kex#803).
            const auto bindsReceiver = [&](const ast::Param& p) {
                return &p == &clause.params.front() && implicitThisName.empty();
            };
            for (const auto& p : clause.params) {
                if (!p.name && p.pattern) {
                    // A range or an unnamed record is tested in the guard, under
                    // the receiver's `@` as without it.
                    const auto* shape = p.pattern->get();
                    if (const auto* at = std::get_if<ast::ThisPattern>(&shape->kind);
                        at && at->inner) {
                        const auto* record = std::get_if<ast::RecordPattern>(&at->inner->kind);
                        if ((record && record->typeName.empty()) ||
                            std::holds_alternative<ast::RangePattern>(at->inner->kind)) {
                            shape = at->inner.get();
                        }
                    }
                    const auto& pk = shape->kind;
                    if (auto* rp = std::get_if<ast::RecordPattern>(&pk)) {
                        std::string rv = fresh("rec");
                        auto vp = std::make_unique<Pattern>();
                        vp->kind = PatKind::Var;
                        vp->name = rv;
                        fc.params.push_back(std::move(vp));
                        recordPatterns.push_back({rv, rp});
                        if (bindsReceiver(p)) {
                            subst["this"] = rv;
                        }
                        if (!rp->typeName.empty()) {
                            recordDispatchTargets.push_back({hir->recordOfPattern(*rp), rv});
                        }
                        if (auto fields = recordFieldTest(*rp, *var(rv))) {
                            // Read only from a record of the written type: the
                            // tag test is not joined in yet here.
                            const auto written =
                                rp->typeName.empty() ? std::string{} : hir->recordOfPattern(*rp);
                            patternTests.push_back(
                                !written.empty() && discriminatingType(written)
                                    ? matchBool(
                                          typeGuard(written, var(rv)), std::move(fields),
                                          litBool(false))
                                    : std::move(fields));
                        }
                        std::vector<std::string> names;
                        collectRecordBindings(*rp, names);
                        for (const auto& name : names) {
                            subst[name] = name;
                        }
                        continue;
                    }
                    if (auto* rgp = std::get_if<ast::RangePattern>(&pk)) {
                        std::string rv = fresh("rng");
                        auto vp = std::make_unique<Pattern>();
                        vp->kind = PatKind::Var;
                        vp->name = rv;
                        fc.params.push_back(std::move(vp));
                        if (bindsReceiver(p)) {
                            subst["this"] = rv;
                        }
                        // Literal bounds ask whether a number or a Char is
                        // within them (kexhq/kex#880); they were dropped,
                        // and `let f(1..5)` took every argument. A Range is
                        // a list here, so only a number is tested.
                        const auto literalBound = [](const ast::PatternPtr& side) {
                            return side && std::holds_alternative<ast::LiteralPattern>(side->kind);
                        };
                        if (auto within = literalBound(rgp->start) || literalBound(rgp->end)
                                              ? rangeMembershipTest(*rgp, rv)
                                              : nullptr) {
                            patternTests.push_back(matchBool(
                                intrin(Op::IsNumber, one(var(rv))), std::move(within),
                                litBool(false)));
                        }
                        if (rgp->start) {
                            if (auto* sv = std::get_if<ast::VarPattern>(&rgp->start->kind)) {
                                prefix.push_back(
                                    {sv->name,
                                     callE("kex_intrinsic_range", "first", 1, one(var(rv)))});
                            }
                        }
                        if (rgp->end) {
                            if (auto* ev = std::get_if<ast::VarPattern>(&rgp->end->kind)) {
                                prefix.push_back(
                                    {ev->name,
                                     callE("kex_intrinsic_range", "last", 1, one(var(rv)))});
                            }
                        }
                        continue;
                    }
                }
                auto lowered = lowerParam(p);
                // Overloads told apart by their parameters' types are one
                // function whose type tests choose the clause: what a
                // clause's parameter is holds only once it is chosen.
                if (overloadedByParamType) {
                    forgetProven(*lowered);
                }
                // `@B(n)` binds `this` beside its parts. Only the first
                // parameter is the receiver; a later `@TimeUnit.Hour` is an
                // argument's shape. In a make function that takes its receiver
                // as its first parameter, a clause's `_` or name there is the
                // receiver too, and `@name` in its body reads it (kexhq/kex#1135).
                if (bindsReceiver(p) &&
                    ((p.pattern && *p.pattern &&
                      std::holds_alternative<ast::ThisPattern>((*p.pattern)->kind)) ||
                     (!currentMakeType.empty() &&
                      (lowered->kind == PatKind::Wild || lowered->kind == PatKind::Var)))) {
                    if (lowered->kind == PatKind::Wild) {
                        lowered->kind = PatKind::Var;
                        lowered->name = "this";
                    } else if (lowered->kind != PatKind::Var) {
                        lowered->alias = "this";
                    }
                    subst["this"] = lowered->kind == PatKind::Var ? lowered->name : "this";
                }
                fc.params.push_back(std::move(lowered));
            }
            // Not for overloads one function chooses between (forgetProven):
            // what this clause takes is known only once it is chosen.
            if (!overloadedByParamType) {
                noteClauseTypes(*fn, clause, implicitThisName.empty() ? 0 : 1, fc);
            }
            fc.test = withTypeGuards(nullptr);
            // The context is in scope for the whole body, so calls inside
            // it pass it along (kexhq/kex#181).
            auto savedContextVar = currentContextVar;
            currentContextVar.clear();
            for (const auto& implicit : implicits) {
                std::string name;
                switch (implicit.kind) {
                    case ImplicitParameter::Kind::Dictionary: {
                        const auto& param = clause.params[implicit.parameter];
                        if (!param.name) {
                            throw LowerError(diag::Code::UnnamedDictionaryParameter);
                        }
                        name = fresh("Dict_" + *param.name + "_" + implicit.name);
                        traitDictionaries[*param.name][implicit.name] = name;
                        break;
                    }
                    case ImplicitParameter::Kind::ReceiverDictionary:
                        name = fresh("Dict_" + implicitThisName + "_" + currentMakeType);
                        traitDictionaries[implicitThisName][currentMakeType] = name;
                        break;
                    case ImplicitParameter::Kind::Type:
                        name = fresh("Type_" + implicit.name);
                        typeParameterVars[implicit.name] = name;
                        break;
                    case ImplicitParameter::Kind::Context:
                        name = fresh("Ctx");
                        currentContextVar = name;
                        break;
                }
                auto pat = std::make_unique<Pattern>();
                pat->kind = PatKind::Var;
                pat->name = name;
                fc.params.push_back(std::move(pat));
            }
            // Overloads discriminated by PARAMETER TYPE need a runtime
            // guard: a declared type is not a Core Erlang pattern, so two
            // clauses whose params are plain variables are identical to
            // the emitter and the FIRST one swallowed every call.
            // `let describe(v: Alpha)` / `let describe(v: Beta)` answered
            // "Alpha" for both on BEAM while the walker dispatched
            // correctly, and moving Net.Socket's `close`/`closed?`
            // overloads inside `module TCP` made a listener reach the
            // connection clause (kexhq/kex#230). The last clause is guarded
            // too: left as a fallback it took whatever no other clause did, so
            // `describe(2.5)` ran the String overload (kexhq/kex#643). A value
            // no overload takes is a missing clause, not the last one's.
            if (overloadedByParamType) {
                ExprPtr guard;
                auto conjoin = [&](ExprPtr test) {
                    guard = guard ? intrin(Op::And, two(std::move(guard), std::move(test)))
                                  : std::move(test);
                };
                for (const auto& p : clause.params) {
                    const auto* declared = dispatchParamType(p);
                    if (!p.name || !declared) {
                        continue;
                    }
                    auto test = declaredTypeTest(*declared, *p.name);
                    if (!test) {
                        continue;
                    }
                    // An argument left out arrives as the sentinel, whose
                    // default is this clause's to give.
                    if (p.defaultValue) {
                        test = intrin(
                            Op::Or, two(intrin(Op::Eq, two(var(*p.name), defaultArgument())),
                                        std::move(test)));
                    }
                    conjoin(std::move(test));
                }
                // Named record-pattern params (`JSON { status, body }`)
                // dispatch on their tag exactly like a plain `reply: JSON`
                // parameter would, but against the fresh var substituted
                // for the pattern (kexhq/kex#347).
                for (const auto& [written, rv] : recordDispatchTargets) {
                    if (discriminatingType(written)) {
                        conjoin(typeGuard(written, var(rv)));
                    }
                }
                if (guard) {
                    fc.guard = std::move(guard);
                }
            }
            for (auto& test : patternTests) {
                fc.guard = fc.guard ? intrin(Op::And, two(std::move(*fc.guard), std::move(test)))
                                    : std::move(test);
            }
            for (const auto& [nm, _] : prefix) {
                subst[nm] = nm;
            }
            if (fn->isSlot || fn->hook != ast::ServingHook::None) {
                subst["sender"] = "sender";
                subst["self"] = "self";
            }
            // Each argument the caller left out, from its default: in
            // parameter order, so a default reads the parameters before it.
            std::vector<std::pair<std::string, ExprPtr>> defaulted;
            for (const auto& p : clause.params) {
                if (!p.name || !p.defaultValue || names::isWildcard(*p.name)) {
                    continue;
                }
                Match chosen;
                chosen.subjects.push_back(var(subst[*p.name]));
                MatchClause omitted;
                omitted.patterns.push_back(atomPattern(kex::names::kDefaultArgument));
                omitted.body = lower(*p.defaultValue);
                chosen.clauses.push_back(std::move(omitted));
                MatchClause given;
                auto any = std::make_unique<Pattern>();
                any->kind = PatKind::Wild;
                given.patterns.push_back(std::move(any));
                given.body = var(subst[*p.name]);
                chosen.clauses.push_back(std::move(given));
                auto value = std::make_unique<Expr>();
                value->node = std::move(chosen);
                const auto bound = fresh(*p.name);
                defaulted.emplace_back(bound, std::move(value));
                subst[*p.name] = bound;
            }
            ExprPtr body;
            if (fn->isSlot || fn->hook != ast::ServingHook::None) {
                body = lowerSlotClause(*fn, clause);
            } else {
                body = lowerBody(clause.body);
            }
            for (auto it = prefix.rbegin(); it != prefix.rend(); ++it) {
                body = makeLet(it->first, std::move(it->second), std::move(body));
            }
            for (auto it = recordPatterns.rbegin(); it != recordPatterns.rend(); ++it) {
                body = wrapRecordPattern(it->first, *it->second, std::move(body));
            }
            if (clause.rescue) {
                body = wrapWithTryCatch(std::move(body), *clause.rescue);
            } else if (irHasEscapingTryThrow(body)) {
                body = wrapPropagateTryError(std::move(body));
            }
            for (auto it = defaulted.rbegin(); it != defaulted.rend(); ++it) {
                body = makeLet(it->first, std::move(it->second), std::move(body));
            }
            fc.body = std::move(body);
            currentContextVar = savedContextVar;
            def.clauses.push_back(std::move(fc));
        }
    }
    traitDictionaries = std::move(savedTraitDictionaries);
    typeParameterVars = std::move(savedTypeParameterVars);
    currentModulePath = std::move(savedModulePath);
    currentFunctionSymbol = std::move(savedFunctionSymbol);
    trustsTypes = true;
    return def;
}

} // namespace kex::ir

namespace kex::ir {

// A slot's body, leaving on every exit as {Tag, Value, New}: the tag says
// what the value is (kex_intrinsic_process:slot_result), and New is `new` as
// it is at that exit. `sender` and `self` are bound around it.
auto Lowering::lowerSlotClause(const ast::FunctionDef& slot, const ast::FunctionClause& clause)
    -> ExprPtr {
    const auto kind = ast::slotKind(
        slot, currentServing ? ast::slotDeclaration(*currentServing, slot.name) : nullptr);
    const auto savedTag = slotExitTag;
    const auto* savedBody = slotTailBody;
    auto savedTail = std::move(slotTail);
    // A `starting` or `stopping` hook leaves the same way, its value unused.
    switch (slot.hook != ast::ServingHook::None ? ast::SlotKind::Async : kind) {
        case ast::SlotKind::Answer: slotExitTag = "kex_slot"; break;
        case ast::SlotKind::Reply: slotExitTag = "kex_reply"; break;
        case ast::SlotKind::Async: slotExitTag = "kex_async"; break;
        case ast::SlotKind::AsyncStop: slotExitTag = "kex_async_stop"; break;
    }
    if (slot.hook != ast::ServingHook::None) {
        slotExitTag = "kex_hook";
    }
    slotTail = [this](ExprPtr value) { return slotExit(std::move(value)); };
    slotTailBody = &clause.body;
    auto body = lowerSlotTailBody(clause.body);
    slotExitTag = savedTag;
    slotTailBody = savedBody;
    slotTail = std::move(savedTail);
    // `sender` is the waiting sender of a slot that answers later; `self`
    // the server's own handle, a Server record on this process.
    std::vector<ExprPtr> server;
    server.push_back(lit(LitKind::Atom, "Server"));
    server.push_back(callE("erlang", "self", 0, {}));
    server.push_back(lit(LitKind::Int, "5000"));
    auto handle = std::make_unique<Expr>();
    handle->node = MakeTuple{std::move(server)};
    body = makeLet("self", std::move(handle), std::move(body));
    return makeLet(
        "sender", callE("erlang", "get", 1, one(lit(LitKind::Atom, "kex_serving_sender"))),
        std::move(body));
}

} // namespace kex::ir

namespace kex::ir {

auto Lowering::noteInseparableOverloads(const ast::FunctionDef& function, const std::string& symbol)
    -> void {
    auto overloads = ast::inseparableOverloads(
        function, [&](const ast::Param& param) { return hir->takesTrait(param); });
    if (overloads.empty()) {
        return;
    }
    // Called at their source arity.
    for (const auto& clause : function.clauses) {
        fnTraitParams.erase(&clause);
    }
    for (std::size_t k = 0; k < overloads.size(); ++k) {
        const auto own = symbol + "@" + std::to_string(k + 1);
        for (const auto* clause : overloads[k]) {
            // An untyped case belongs to every overload of its arity, so it
            // names none of them.
            const bool typed = std::any_of(
                clause->params.begin(), clause->params.end(),
                [](const ast::Param& param) { return param.type || param.signatureType; });
            if (typed) {
                overloadSymbols.emplace(clause, own);
            }
        }
    }
    inseparableFunctions[&function] = {symbol, std::move(overloads)};
}

auto Lowering::lowerInseparableOverloads(const ast::FunctionDef& function) -> std::vector<FunDef> {
    std::vector<FunDef> out;
    const auto found = inseparableFunctions.find(&function);
    if (found == inseparableFunctions.end()) {
        return out;
    }
    const auto& [symbol, overloads] = found->second;
    for (std::size_t k = 0; k < overloads.size(); ++k) {
        clauseFilter = &overloads[k];
        out.push_back(lowerFunctionGroup({&function}, "", symbol + "@" + std::to_string(k + 1)));
        clauseFilter = nullptr;
    }

    return out;
}

auto Lowering::declaredTypeTest(const ast::TypeExpr& type, const std::string& subject) -> ExprPtr {
    // A union passes a value one of its members takes: spelled whole,
    // `Integer | String` named no type, so its clause went unguarded and took
    // every call, the `Bool` overload's included (kexhq/kex#831). A union with
    // a member no guard can test is left unguarded.
    if (const auto* either = std::get_if<ast::UnionType>(&type.kind)) {
        if (!either->left || !either->right) {
            return nullptr;
        }
        auto left = declaredTypeTest(*either->left, subject);
        auto right = left ? declaredTypeTest(*either->right, subject) : nullptr;
        if (!right) {
            return nullptr;
        }
        return intrin(Op::Or, two(std::move(left), std::move(right)));
    }
    const auto written = guardTypeOf(type);

    return discriminatingType(written) ? typeGuard(written, var(subject)) : nullptr;
}

auto Lowering::lowerFreeFunction(const ast::FunctionDef& function, const std::string& symbol)
    -> FunDef {
    const auto found = inseparableFunctions.find(&function);
    const auto traitsOf = [&](const ast::FunctionClause* clause) {
        return std::ranges::count_if(
            clause->params, [&](const ast::Param& param) { return hir->takesTrait(param); });
    };
    const bool byTrait =
        found != inseparableFunctions.end() &&
        std::ranges::any_of(function.clauses, [&](const ast::FunctionClause& clause) {
            return traitsOf(&clause) > 0;
        });
    if (!byTrait) {
        return lowerFunctionGroup({&function}, "", symbol);
    }
    // Each overload's own function, those with the fewest traits first.
    struct Choice {
        std::string own;
        const ast::FunctionClause* clause;
    };
    std::vector<Choice> choices;
    const auto& overloads = found->second.overloads;
    for (std::size_t k = 0; k < overloads.size(); ++k) {
        const auto typed = std::ranges::find_if(
            overloads[k], [&](const auto* clause) { return overloadSymbols.contains(clause); });
        if (typed != overloads[k].end()) {
            choices.push_back({overloadSymbols.at(*typed), *typed});
        }
    }
    std::ranges::stable_sort(choices, [&](const Choice& a, const Choice& b) {
        return traitsOf(a.clause) < traitsOf(b.clause);
    });
    FunDef def;
    def.name = symbol;
    def.hasCapabilityContext = threadsCapabilities() && function.isFoul;
    def.arity =
        static_cast<int>(function.clauses[0].params.size()) + (def.hasCapabilityContext ? 1 : 0);
    for (const auto& choice : choices) {
        FunClause clause;
        std::vector<ExprPtr> args;
        const auto take = [&](const std::string& name) {
            auto pattern = std::make_unique<Pattern>();
            pattern->kind = PatKind::Var;
            pattern->name = name;
            clause.params.push_back(std::move(pattern));
            args.push_back(var(name));
        };
        for (const auto& param : choice.clause->params) {
            const auto name = fresh("Choice");
            take(name);
            const auto* declared = dispatchParamType(param);
            auto test =
                declared && !hir->takesTrait(param) ? declaredTypeTest(*declared, name) : ExprPtr{};
            if (!test) {
                continue;
            }
            if (param.defaultValue) {
                test = intrin(
                    Op::Or,
                    two(intrin(Op::Eq, two(var(name), defaultArgument())), std::move(test)));
            }
            clause.guard = clause.guard
                               ? intrin(Op::And, two(std::move(*clause.guard), std::move(test)))
                               : std::move(test);
        }
        if (def.hasCapabilityContext) {
            take(fresh("ChoiceCtx"));
        }
        clause.body = callE("", choice.own, def.arity, std::move(args));
        def.clauses.push_back(std::move(clause));
    }

    return def;
}

auto Lowering::separateDictionaryArities(std::vector<FunDef>& functions) -> void {
    const auto sourceArity = [](const FunDef& fn) {
        return fn.arity - static_cast<int>(fn.dictionaryTraits.size());
    };
    // The source arities found at each name and arity, a wrapper's own too.
    std::map<std::pair<std::string, int>, std::set<int>> meeting;
    for (const auto& fn : functions) {
        meeting[{fn.name, fn.arity}].insert(sourceArity(fn));
        meeting[{fn.name, sourceArity(fn)}].insert(sourceArity(fn));
    }
    std::vector<FunDef> wrappers;
    for (auto& fn : functions) {
        if (fn.dictionaryTraits.empty() || meeting.at({fn.name, fn.arity}).size() < 2) {
            continue;
        }
        const auto name = fn.name;
        const auto own = "with$" + std::to_string(sourceArity(fn)) + "$" + name;
        fn.name = own;
        auto wrapper = makeDictionaryWrapper(fn);
        if (!wrapper) {
            fn.name = name;
            continue;
        }
        wrapper->name = name;
        wrapper->isFreeFunction = fn.isFreeFunction;
        wrapper->declaringModule = fn.declaringModule;
        wrappers.push_back(std::move(*wrapper));
    }
    for (auto& wrapper : wrappers) {
        functions.push_back(std::move(wrapper));
    }
}

auto Lowering::selectedOverloadSymbol(const ast::FunctionCall& call) const -> std::string {
    return overloadSymbolOf(hir->selectedSignatureOf(call));
}

auto Lowering::selectedOverloadSymbol(const ast::DotCall& call) const -> std::string {
    return overloadSymbolOf(hir->selectedSignatureOf(call));
}

auto Lowering::overloadSymbolOf(const semantic::Signature* selected) const -> std::string {
    if (!selected || !selected->clause) {
        return {};
    }
    const auto found = overloadSymbols.find(selected->clause);

    return found == overloadSymbols.end() ? std::string{} : found->second;
}

} // namespace kex::ir
