// Control flow functions of Lowering, out of line (see lowering.hxx).
#include "lowering.hxx"
#include "runtime_modules.hxx"
#include "primitives.hxx"
#include "../semantic/module_reach.hxx"
#include "../ast/walk.hxx"

#include <algorithm>

namespace kex::ir {

// Lower a branch body in its own scope (branch-local bindings must not
// leak into sibling branches or the code after the `if`/`match`).
auto Lowering::lowerBodyScoped(const std::vector<ast::ExprPtr>& body) -> ExprPtr {
    auto snap = subst;
    auto r = lowerBody(body);
    subst = snap;
    return r;
}

// `if let Pat = scrutinee ... [else ...]`: match Pat, else fall through. The
// pattern's names are bound while +lowerThen+ lowers the body, so a body
// lowered with its loop's continuation still sees them.
auto Lowering::lowerIfLet(
    const ast::IfExpr& n,
    const std::function<ExprPtr()>& lowerThen,
    const std::function<ExprPtr()>& lowerElse) -> ExprPtr {
    auto subj = lower(n.condition); // condition holds the scrutinee
    auto snap = subst;
    // `if let { a, b } = x`: same structural test as a match arm.
    if (auto* rp = std::get_if<ast::RecordPattern>(&n.letPattern->kind);
        rp && rp->typeName.empty()) {
        std::string sv = fresh("Anon");
        std::vector<std::string> names;
        collectRecordBindings(*rp, names);
        for (const auto& name : names) {
            subst[name] = name;
        }
        auto thenP = wrapAnonymousRecordPattern(sv, *rp, lowerThen());
        auto test = anonymousRecordTest(sv, *rp);
        if (anonymousRecordCanMiss(*rp)) {
            // `if let { name: "root" } = user`: a field that does not match
            // takes the else branch, as the walker does.
            test = matchBool(
                std::move(test),
                wrapAnonymousRecordPattern(sv, *rp, litBool(true), []() { return litBool(false); }),
                litBool(false));
        }
        subst = snap;
        auto elseP = lowerElse();
        return makeLet(
            sv, std::move(subj), matchBool(std::move(test), std::move(thenP), std::move(elseP)));
    }
    auto pat = lowerPattern(n.letPattern);
    auto test = withTypeGuards(nullptr);
    auto thenP = lowerThen();
    subst = snap;
    auto elseP = lowerElse();
    Match m;
    m.subjects.push_back(std::move(subj));
    MatchClause hit;
    hit.patterns.push_back(std::move(pat));
    hit.body = std::move(thenP);
    if (test) {
        hit.guard = std::move(test);
        m.guards = GuardExpansion::Source;
        m.unmatchedAt = faultPrefix();
    }
    MatchClause miss;
    miss.patterns.push_back(wildPat());
    miss.body = std::move(elseP);
    m.clauses.push_back(std::move(hit));
    m.clauses.push_back(std::move(miss));
    auto e = std::make_unique<Expr>();
    e->node = std::move(m);
    return e;
}

// `lowered`, whose value is that of `last`, answering `()` instead: a branch
// of a conditional without `else`, which is Void whatever the branch ends in.
// One the checker typed as Void answers `()` by itself, and is left in tail
// position: a recursive loop ends in such an `if`.
auto Lowering::withoutValue(const ast::Expr& last, ExprPtr lowered) -> ExprPtr {
    const auto type = hir->typeOf(last);
    if (std::holds_alternative<ast::AssignExpr>(last.kind)) {
        return makeLet(fresh("Unused"), std::move(lowered), litUnit());
    }
    if (!type || std::holds_alternative<semantic::UnknownType>(type->kind) ||
        std::holds_alternative<semantic::NeverType>(type->kind) || semantic::isVoidType(type)) {
        return lowered;
    }
    return makeLet(fresh("Unused"), std::move(lowered), litUnit());
}

auto Lowering::lowerIf(const ast::IfExpr& n) -> ExprPtr {
    return lowerIf(
        n,
        [&](const std::vector<ast::ExprPtr>& body) {
            auto taken = lowerBodyScoped(body);
            return n.elseBody || body.empty() ? std::move(taken)
                                              : withoutValue(*body.back(), std::move(taken));
        },
        [] { return litUnit(); });
}

auto Lowering::lowerIf(
    const ast::IfExpr& n,
    const BranchLowering& lowerBranch,
    const std::function<ExprPtr()>& lowerNone) -> ExprPtr {
    // What runs when the first condition fails: the `elif`s in order, then the
    // `else`. An `if let` whose pattern misses goes on to them too.
    const auto lowerRest = [&]() -> ExprPtr {
        ExprPtr rest = n.elseBody ? lowerBranch(*n.elseBody) : lowerNone();
        for (auto it = n.elifs.rbegin(); it != n.elifs.rend(); ++it) {
            auto condition = lower(it->first);
            auto taken = lowerBranch(it->second);
            rest = matchBool(std::move(condition), std::move(taken), std::move(rest));
        }
        return rest;
    };
    if (n.letPattern) {
        return lowerIfLet(n, [&] { return lowerBranch(n.thenBody); }, lowerRest);
    }
    auto rest = lowerRest();
    auto condition = lower(n.condition);
    auto taken = lowerBranch(n.thenBody);
    return matchBool(std::move(condition), std::move(taken), std::move(rest));
}

auto Lowering::lowerMatch(const ast::MatchExpr& n) -> ExprPtr {
    return lowerMatch(n, [&](const ast::ExprPtr& arm) { return lower(arm); });
}

auto Lowering::lowerMatch(const ast::MatchExpr& n, const ArmLowering& lowerArm) -> ExprPtr {
    // Range-pattern dispatch: ranges materialize as ascending lists, so a
    // `(x..y)` / `(-10..-1)` clause can't match structurally. Bind the
    // subject once, then dispatch on its <first, last> bounds as a
    // 2-subject match — each RangePattern becomes <startPat, endPat>.
    bool rangeMode = std::any_of(n.clauses.begin(), n.clauses.end(), [](const ast::MatchClause& c) {
        return std::any_of(c.patterns.begin(), c.patterns.end(), [](const ast::PatternPtr& p) {
            return std::holds_alternative<ast::RangePattern>(p->kind);
        });
    });

    // `match subj do |x| ... end` binds the subject to `x`, in scope for
    // every clause's guard/body → let-bind it and match the bound var.
    // A match that only tells the interpreter from compiled code is settled
    // here, whatever the backend: this is compiled code, and any of its backends
    // will do. So the branch folds (`List.map` picks its compiled body by it, and
    // the specialize-blocks pass must see only that).
    ExprPtr subjIr =
        semantic::tellsInterpretedFromCompiled(n)
            ? lit(LitKind::Atom,
                  kex::mangle::constructorTag(names::kBackendType, names::kBeamBackend))
            : lower(n.subject);
    ExprPtr letWrap;
    std::string subjVar;
    std::optional<std::string> subjPrev; // outer mapping to restore on exit
    if (n.subjectBinding) {
        subjVar = *n.subjectBinding;
        if (auto it = subst.find(subjVar); it != subst.end()) {
            subjPrev = it->second;
        }
        std::string ssa = subjPrev ? fresh(subjVar) : subjVar;
        subst[subjVar] = ssa;
        letWrap = std::move(subjIr);
        subjIr = var(ssa);
    }
    auto e = rangeMode ? lowerRangeMatch(n, std::move(subjIr), lowerArm)
                       : lowerPlainMatch(n, std::move(subjIr), lowerArm);
    if (letWrap) {
        auto r = makeLet(currentName(subjVar), std::move(letWrap), std::move(e));
        if (subjPrev) {
            subst[subjVar] = *subjPrev;
        } else {
            subst.erase(subjVar);
        }
        return r;
    }
    return e;
}

auto Lowering::lowerPlainMatch(
    const ast::MatchExpr& n, ExprPtr subject, const ArmLowering& lowerArm) -> ExprPtr {
    std::vector<ExprPtr> subjects;
    subjects.push_back(std::move(subject));
    std::vector<MatchClause> cls;
    for (const auto& cl : n.clauses) {
        auto snap = subst;
        MatchClause mc;
        if (const auto* anon = anonymousRecordPattern(cl.patterns)) {
            // Structural: bind the subject, test its tag in the guard, and
            // read the fields in the body (and in a user `when`, which can
            // only run once the fields exist).
            std::string sv = fresh("Anon");
            auto pv = std::make_unique<Pattern>();
            pv->kind = PatKind::Var;
            pv->name = sv;
            mc.patterns.push_back(std::move(pv));
            std::vector<std::string> names;
            collectRecordBindings(*anon, names);
            for (const auto& name : names) {
                subst[name] = name;
            }
            auto test = anonymousRecordTest(sv, *anon);
            // A field that does not match (`{ name: "root" }` given "Ada")
            // moves on to the next arm, as the walker does, rather than
            // raising "pattern mismatch" from the body.
            if (cl.guard || anonymousRecordCanMiss(*anon)) {
                test = matchBool(
                    std::move(test),
                    wrapAnonymousRecordPattern(
                        sv, *anon, cl.guard ? lower(*cl.guard) : litBool(true),
                        []() { return litBool(false); }),
                    litBool(false));
            }
            mc.guard = std::move(test);
            mc.body = wrapAnonymousRecordPattern(sv, *anon, lowerArm(cl.body));
            subst = snap;
            cls.push_back(std::move(mc));
            continue;
        }
        // `1, 2, 3 => ...` lists alternatives for the one subject: each
        // becomes its own clause with the arm's guard and body, since a
        // Core Erlang clause holds one pattern per subject.
        for (const auto& p : cl.patterns) {
            MatchClause alt;
            alt.patterns.push_back(lowerPattern(p));
            // `when` guards lower as ordinary expressions; the `guards` pass
            // moves the predicate out of BEAM guard position into a nested
            // match.
            alt.guard = withTypeGuards(cl.guard ? lower(*cl.guard) : nullptr);
            alt.body = lowerArm(cl.body);
            subst = snap;
            cls.push_back(std::move(alt));
        }
    }
    return sourceMatch(std::move(subjects), std::move(cls));
}

auto Lowering::lowerReceivePattern(
    const ast::MatchClause& clause, std::vector<Binding>& constants, ReceiveClause& out) -> void {
    auto* const outer = std::exchange(receiveConstants, &constants);
    out.pattern = clause.patterns.empty() ? wildPat() : lowerPattern(clause.patterns[0]);
    receiveConstants = outer;
    // The VM's own guard cannot hold a type pattern's test.
    if (!pendingTypeGuards.empty()) {
        throw LowerError(diag::Code::TypePatternInReceive);
    }
    for (auto& test : std::exchange(receiveTests, {})) {
        out.guard = out.guard ? intrin(Op::Both, two(std::move(*out.guard), std::move(test)))
                              : std::move(test);
    }
}

auto Lowering::lowerReceive(const ast::ReceiveExpr& n) -> ExprPtr {
    Receive r;
    std::vector<Binding> constants;
    if (n.senderBinding) {
        r.senderVar = *n.senderBinding;
    }
    for (const auto& cl : n.clauses) {
        auto snap = subst;
        if (n.senderBinding) {
            subst[*n.senderBinding] = *n.senderBinding;
        }
        ReceiveClause rc;
        lowerReceivePattern(cl, constants, rc);
        rc.body = lower(cl.body);
        subst = snap;
        r.clauses.push_back(std::move(rc));
    }
    if (n.timeout) {
        // A timeout only ever arrives with its `after` clause — the parser
        // reads the two together, and an empty body reaches here as an
        // empty BlockExpr, not an absent one. The None fallback is for a
        // ReceiveExpr assembled some other way: a timeout emitted without
        // an after branch is a receive that blocks forever instead of
        // expiring, so it yields None like the walker does
        // (scheduler.hxx:115).
        r.timeout = lowerReceiveTimeout(*n.timeout);
        r.afterBody = n.afterBody ? lower(*n.afterBody) : lit(LitKind::None, "none");
    }
    auto e = std::make_unique<Expr>();
    e->node = std::move(r);
    return wrapLets(constants, std::move(e));
}

// A match with range-pattern clauses. Bind the subject, then match on its
// <hd, last> bounds; each `(a..b)` clause → the 2-pattern `<a, b>`.
auto Lowering::scalarRangeSubject(const ast::Expr& subject) const -> bool {
    const auto type = hir->typeOf(subject);
    if (!type) {
        return false;
    }
    if (const auto* primitive = std::get_if<semantic::PrimitiveType>(&type->kind)) {
        return primitive->kind == semantic::PrimitiveType::Integer ||
               primitive->kind == semantic::PrimitiveType::Char;
    }
    return std::holds_alternative<semantic::SizedIntType>(type->kind) ||
           std::holds_alternative<semantic::SizedFloatType>(type->kind);
}

auto Lowering::rangeMembershipTest(const ast::RangePattern& range, const std::string& v)
    -> ExprPtr {
    std::vector<ExprPtr> tests;
    for (const auto* side : {&range.start, &range.end}) {
        if (!*side || std::holds_alternative<ast::WildcardPattern>((**side).kind)) {
            continue;
        }
        const auto* literal = std::get_if<ast::LiteralPattern>(&(**side).kind);
        if (!literal) {
            return nullptr;
        }
        LitKind kind;
        switch (literal->literal.type) {
            case TokenType::Integer: kind = LitKind::Int; break;
            case TokenType::Float: kind = LitKind::Float; break;
            case TokenType::Char: kind = LitKind::Char; break;
            default: return nullptr;
        }
        const bool lower = side == &range.start;
        tests.push_back(
            intrin(lower ? Op::Gte : Op::Lte, two(var(v), lit(kind, literal->literal.value))));
    }
    if (tests.empty()) {
        return litBool(true);
    }
    if (tests.size() == 1) {
        return std::move(tests.front());
    }
    return intrin(Op::And, two(std::move(tests[0]), std::move(tests[1])));
}

auto Lowering::lowerRangeMatch(
    const ast::MatchExpr& n, ExprPtr subject, const ArmLowering& lowerArm) -> ExprPtr {
    const std::string sv = fresh("RSubj");
    std::vector<ExprPtr> subjects;
    std::vector<MatchClause> cls;
    // On a number or a Char each range arm asks whether the subject is within
    // its bounds, and every other arm matches the subject as it would in any
    // match (kexhq/kex#880).
    const bool scalar = n.subject && scalarRangeSubject(*n.subject);
    if (scalar) {
        subjects.push_back(var(sv));
    } else {
        subjects.push_back(callE(runtime::kRange, "first", 1, one(var(sv))));
        subjects.push_back(callE(runtime::kRange, "last", 1, one(var(sv))));
    }
    for (const auto& cl : n.clauses) {
        auto snap = subst;
        // One clause per alternative, as in lowerPlainMatch: `1, 2 =>` beside
        // a `3..9 =>` kept only its 1 (kexhq/kex#1436).
        for (const auto& p : cl.patterns) {
            MatchClause mc;
            ExprPtr within;
            const auto* range = std::get_if<ast::RangePattern>(&p->kind);
            if (scalar && range) {
                const auto in = fresh("In");
                auto pv = std::make_unique<Pattern>();
                pv->kind = PatKind::Var;
                pv->name = in;
                mc.patterns.push_back(std::move(pv));
                within = rangeMembershipTest(*range, in);
                if (!within) {
                    within = litBool(false);
                }
            } else if (scalar) {
                mc.patterns.push_back(lowerPattern(p));
            } else if (range) {
                mc.patterns.push_back(range->start ? lowerPattern(range->start) : wildPat());
                mc.patterns.push_back(range->end ? lowerPattern(range->end) : wildPat());
            } else {
                // A non-range clause (e.g. a bare `_`) spans both bounds.
                mc.patterns.push_back(wildPat());
                mc.patterns.push_back(wildPat());
            }
            auto guard = cl.guard ? lower(*cl.guard) : nullptr;
            if (within && guard) {
                guard = matchBool(std::move(within), std::move(guard), litBool(false));
            } else if (within) {
                guard = std::move(within);
            }
            mc.guard = withTypeGuards(std::move(guard));
            mc.body = lowerArm(cl.body);
            subst = snap;
            cls.push_back(std::move(mc));
        }
    }
    auto e = sourceMatch(std::move(subjects), std::move(cls));
    return makeLet(sv, std::move(subject), std::move(e));
}

// Collect the names a loop body reassigns — plain `x = ...` AND mutating
// `x.push!(..)` calls — recursing through if/match/block/nested-loops and the
// blocks passed to calls, but no other lambda. These become the loop's
// threaded state.

// A body's own statements, in order. A name a `let` or `var` there declares
// is that body's from then on: reassigning it is no mutation of the outer
// name it shadows, which would otherwise be threaded out and replaced by the
// inner value (kexhq/kex#999). Every body goes through here: an `if` arm, a
// `while` or `loop` body, a block passed to a call.
void Lowering::collectBodyMutated(
    const std::vector<ast::ExprPtr>& body, std::unordered_set<std::string>& out) {
    std::unordered_set<std::string> declared;
    for (const auto& s : body) {
        std::unordered_set<std::string> found;
        collectMutated(s, found);
        for (const auto& name : found) {
            if (!declared.count(name)) {
                out.insert(name);
            }
        }
        if (!s) {
            continue;
        }
        const ast::PatternPtr* pattern = nullptr;
        if (const auto* letDecl = std::get_if<ast::LetExpr>(&s->kind)) {
            pattern = &letDecl->pattern;
        } else if (const auto* varDecl = std::get_if<ast::VarExpr>(&s->kind)) {
            pattern = &varDecl->pattern;
        }
        if (pattern && *pattern) {
            if (const auto* named = std::get_if<ast::VarPattern>(&(*pattern)->kind)) {
                declared.insert(named->name);
            }
        }
    }
}

void Lowering::collectMutated(const ast::ExprPtr& e, std::unordered_set<std::string>& out) {
    if (!e) {
        return;
    }
    // A block passed to a call reassigns as its statement does: the
    // statement threads it (lowerThreadedStatement).
    const auto collectPassedBlocks = [&](const auto& call, std::unordered_set<std::string>& into) {
        const auto block = [&](const ast::ExprPtr& passed) {
            const auto* lambda = passed ? std::get_if<ast::Lambda>(&passed->kind) : nullptr;
            if (!lambda || lambda->collection) {
                return;
            }
            std::unordered_set<std::string> inner;
            collectBodyMutated(lambda->body, inner);
            for (const auto& p : lambda->params) {
                inner.erase(p.name);
            }
            into.insert(inner.begin(), inner.end());
        };
        for (const auto& a : call.args) {
            block(a);
        }
        if (call.block) {
            block(*call.block);
        }
    };
    const auto collectBody = [&](const std::vector<ast::ExprPtr>& body) {
        collectBodyMutated(body, out);
    };
    std::visit(
        [&](const auto& nn) {
            using T = std::decay_t<decltype(nn)>;
            if constexpr (std::is_same_v<T, ast::AssignExpr>) {
                out.insert(nn.name);
            } else if constexpr (std::is_same_v<T, ast::DotCall>) {
                if (nn.mutating && nn.receiver) {
                    if (auto* id = std::get_if<ast::Identifier>(&nn.receiver->kind)) {
                        out.insert(id->name);
                    }
                }
                collectPassedBlocks(nn, out);
            } else if constexpr (std::is_same_v<T, ast::FunctionCall>) {
                collectPassedBlocks(nn, out);
            } else if constexpr (std::is_same_v<T, ast::IfExpr>) {
                collectBody(nn.thenBody);
                if (nn.elseBody) {
                    collectBody(*nn.elseBody);
                }
                for (auto& [c, b] : nn.elifs) {
                    collectBody(b);
                }
            } else if constexpr (std::is_same_v<T, ast::MatchExpr>) {
                for (auto& cl : nn.clauses) {
                    collectMutated(cl.body, out);
                }
            } else if constexpr (std::is_same_v<T, ast::ReceiveExpr>) {
                for (auto& cl : nn.clauses) {
                    collectMutated(cl.body, out);
                }
                if (nn.afterBody) {
                    collectMutated(*nn.afterBody, out);
                }
            } else if constexpr (std::is_same_v<T, ast::BlockExpr>) {
                collectBody(nn.body);
            } else if constexpr (std::is_same_v<T, ast::LoopExpr>) {
                collectBody(nn.body);
            } else if constexpr (std::is_same_v<T, ast::WhileExpr>) {
                collectBody(nn.body);
            } else if constexpr (std::is_same_v<T, ast::TryingExpr>) {
                collectBody(nn.body);
                for (auto& cl : nn.rescue.clauses) {
                    collectMutated(cl.body, out);
                }
                collectBody(nn.rescue.catchAllBody);
            } else if constexpr (std::is_same_v<T, ast::WithExpr>) {
                collectBody(nn.body);
            }
        },
        e->kind);
    // An assignment nested in an argument or operand (`f(x = 1)`) is
    // hoisted ahead of its statement, and reassigns as one does.
    ast::forEachOperand(*e, [&](const ast::ExprPtr& child) { collectMutated(child, out); });
}

// A loop in expression position has no continuation to thread its state
// into: the rebound names would only be in scope inside the expression
// itself, so mutations could not escape it. Reject that up front rather
// than emitting Core that references them afterwards.
auto Lowering::requireNoOuterMutation(const std::vector<ast::ExprPtr>& body, const char* what)
    -> void {
    std::unordered_set<std::string> mset;
    collectBodyMutated(body, mset);
    for (const auto& v : mset) {
        if (subst.count(v)) {
            throw LowerError(diag::Code::ExpressionCannotAssign, {{"keyword", what}, {"name", v}});
        }
    }
}

// The loop's current threaded-state value: bare var for one, tuple for
// several, `()` for none.
auto Lowering::stateExpr(const std::vector<std::string>& mutVars) -> ExprPtr {
    if (mutVars.empty()) {
        return litUnit();
    }
    if (mutVars.size() == 1) {
        return var(currentName(mutVars[0]));
    }
    std::vector<ExprPtr> els;
    for (const auto& v : mutVars) {
        els.push_back(var(currentName(v)));
    }
    auto e = std::make_unique<Expr>();
    e->node = MakeTuple{std::move(els)};
    return e;
}

// What a loop answers when it ends: its state, for what follows it to read,
// or `()` when it is the last statement. The loop gives that itself, so the
// call that starts it stays a tail call: a server's `loop` runs in no frame of
// the function around it, and hot code reload can purge that one.
auto Lowering::loopExit(const std::string& loopFn, const std::vector<std::string>& mutVars)
    -> ExprPtr {
    return lastLoops.contains(loopFn) ? litUnit() : stateExpr(mutVars);
}

auto Lowering::tailCall(const std::string& loopFn, const std::vector<std::string>& mutVars)
    -> ExprPtr {
    auto ctrIt = loopCounters.find(loopFn);
    const std::string ctr = ctrIt == loopCounters.end() ? "" : ctrIt->second;
    std::vector<ExprPtr> args;
    std::string bumped;
    for (const auto& v : mutVars) {
        if (!ctr.empty() && v == ctr) {
            // Call arguments must be atomic, so the +1 gets its own let.
            bumped = fresh(ctr);
            args.push_back(var(bumped));
        } else {
            args.push_back(var(currentName(v)));
        }
    }
    auto e = std::make_unique<Expr>();
    e->node = Call{"", loopFn, (int)mutVars.size(), std::move(args), false};
    if (bumped.empty()) {
        return e;
    }
    return makeLet(
        bumped, intrin(Op::Add, two(var(currentName(ctr)), litInt(1)), Operands::Integer),
        std::move(e));
}

// A `let` binding's value: a local `let UPPER = ...` binds the body's
// value, not the zero-arg function the parser wraps it in, so apply the
// fun immediately (kexhq/kex#603). The fun's own return scope keeps a
// `return` inside the body from escaping, matching the walker's eager
// call; anything else lowers as written.
auto Lowering::lowerBindingValue(const ast::LetExpr& le) -> ExprPtr {
    if (!ast::isLocalConstantBind(le.pattern, le.value)) {
        return lower(le.value);
    }
    std::vector<Binding> binds;
    auto fun = atomize(le.value, binds);
    auto call = std::make_unique<Expr>();
    call->node = CallIndirect{std::move(fun), {}, false};
    return wrapLets(binds, std::move(call));
}

// If `e` is a break/next/return, its loop-control IR; else nullptr.
auto Lowering::loopControl(
    const ast::ExprPtr& e, const std::string& loopFn, const std::vector<std::string>& mutVars)
    -> ExprPtr {
    if (std::holds_alternative<ast::BreakExpr>(e->kind)) {
        return loopExit(loopFn, mutVars);
    }
    if (std::holds_alternative<ast::NextExpr>(e->kind)) {
        return tailCall(loopFn, mutVars);
    }
    if (auto* re = std::get_if<ast::ReturnExpr>(&e->kind)) {
        auto ex = std::make_unique<Expr>();
        ex->node = Return{slotReturn(lower(re->value))};
        return ex;
    }
    return nullptr;
}

// Lower a loop body's statements in loop context. `onEnd()` is spliced in
// once the statements are exhausted — for the loop's own top-level body it
// tail-calls the loop (next iteration); for an if/match branch it is "the
// rest of the enclosing loop body". break yields the state, next
// tail-calls, assignments/mutations rebind and thread forward, and
// if/match/nested-loop recurse with the appropriate continuation. This one
// callback-driven pass replaces what the string emitter did with three
// separate, partly-overlapping loop-body walkers.
auto Lowering::lowerLoopBodyFrom(
    const std::vector<ast::ExprPtr>& body,
    size_t i,
    const std::string& loopFn,
    const std::vector<std::string>& mutVars,
    const std::function<ExprPtr()>& onEnd,
    size_t end) -> ExprPtr {
    if (i >= std::min(end, body.size())) {
        return onEnd();
    }
    const auto& e = body[i];
    auto cont = [&]() -> ExprPtr {
        return lowerLoopBodyFrom(body, i + 1, loopFn, mutVars, onEnd, end);
    };
    // A statement passing a block that reassigns variables around it.
    if (auto threaded = lowerThreadedStatement(e, [&](ExprPtr value) -> ExprPtr {
            std::string name;
            if (const auto* le = std::get_if<ast::LetExpr>(&e->kind)) {
                name = std::get<ast::VarPattern>(le->pattern->kind).name;
                immutableBindings.insert(name);
            } else if (const auto* ve = std::get_if<ast::VarExpr>(&e->kind)) {
                name = std::get<ast::VarPattern>(ve->pattern->kind).name;
                immutableBindings.erase(name);
            } else if (const auto* ae = std::get_if<ast::AssignExpr>(&e->kind)) {
                name = ae->name;
            }
            if (name.empty()) {
                return makeLet(fresh("Statement"), std::move(value), cont());
            }
            curryOrigin.erase(name);
            const auto ssa = fresh(name);
            subst[name] = ssa;
            return makeLet(ssa, std::move(value), cont());
        })) {
        return threaded;
    }
    if (std::holds_alternative<ast::BreakExpr>(e->kind)) {
        return loopExit(loopFn, mutVars);
    }
    if (std::holds_alternative<ast::NextExpr>(e->kind)) {
        return tailCall(loopFn, mutVars);
    }
    if (auto* ti = std::get_if<ast::TrailingIf>(&e->kind)) {
        if (auto ctrl = loopControl(ti->expr, loopFn, mutVars)) {
            // The condition must be lowered against the subst in effect
            // HERE: cont() lowers the rest of the loop body, which
            // rebinds mutated vars to fresh SSA names. Passing both as
            // arguments to matchBool() leaves them unsequenced, and a
            // compiler that evaluates right-to-left (gcc on x86_64) then
            // renders the condition with names bound later in the body —
            // an unbound variable in the emitted Core Erlang.
            auto c = lower(ti->condition);
            auto rest = cont();
            return matchBool(std::move(c), std::move(ctrl), std::move(rest));
        }
    }
    if (auto* ae = std::get_if<ast::AssignExpr>(&e->kind)) {
        return bindAssignment(e, *ae, cont);
    }
    if (auto* ve = std::get_if<ast::VarExpr>(&e->kind)) {
        if (auto* vp = ve->pattern ? std::get_if<ast::VarPattern>(&ve->pattern->kind) : nullptr) {
            auto val = lower(ve->value);
            std::string nv = fresh(vp->name);
            subst[vp->name] = nv;
            immutableBindings.erase(vp->name);
            if (const auto* curry = std::get_if<ast::CurryExpr>(&ve->value->kind);
                curry && curry->argGroups.empty() && !curry->isOperator && curry->module.empty()) {
                curryOrigin[vp->name] = curry->name;
            } else {
                curryOrigin.erase(vp->name);
            }
            return makeLet(nv, std::move(val), cont());
        }
        auto val = lower(ve->value);
        auto pat = lowerPattern(ve->pattern);
        auto test = withTypeGuards(nullptr);
        // Destructured names are mutable: reassignment and `!` rebind
        // them, so they must not linger in immutableBindings.
        if (ve->pattern) {
            std::vector<std::string> names;
            patternBoundNames(ve->pattern, names);
            for (const auto& name : names) {
                immutableBindings.erase(name);
            }
        }
        auto rest = cont();
        currentLoc = &e->location;
        return makeMatch1(std::move(val), std::move(pat), std::move(rest), std::move(test));
    }
    if (auto* le = std::get_if<ast::LetExpr>(&e->kind)) {
        if (auto* vp = std::get_if<ast::VarPattern>(&le->pattern->kind)) {
            auto val = lowerBindingValue(*le);
            std::string nv = fresh(vp->name);
            subst[vp->name] = nv;
            immutableBindings.insert(vp->name);
            if (const auto* curry = std::get_if<ast::CurryExpr>(&le->value->kind);
                curry && curry->argGroups.empty() && !curry->isOperator && curry->module.empty()) {
                curryOrigin[vp->name] = curry->name;
            } else {
                curryOrigin.erase(vp->name);
            }
            return makeLet(nv, std::move(val), cont());
        }
        auto val = lower(le->value);
        auto pat = lowerPattern(le->pattern);
        auto test = withTypeGuards(nullptr);
        // Collect destructured names as immutable.
        if (le->pattern) {
            if (auto* vp = std::get_if<ast::VarPattern>(&le->pattern->kind)) {
                immutableBindings.insert(vp->name);
            }
        }
        auto rest = cont();
        currentLoc = &e->location;
        return makeMatch1(std::move(val), std::move(pat), std::move(rest), std::move(test));
    }
    if (auto* mc = std::get_if<ast::DotCall>(&e->kind); mc && mc->mutating && mc->receiver) {
        if (auto* id = std::get_if<ast::Identifier>(&mc->receiver->kind)) {
            if (immutableBindings.count(id->name)) {
                const auto loc = faultPrefix();
                auto ex = std::make_unique<Expr>();
                ex->node = Call{
                    primitives::kModule, primitives::kFail, 1,
                    one(lit(
                        LitKind::String,
                        loc + "runtime error: cannot use '!' on immutable binding: " + id->name)),
                    false};
                return ex;
            }
            auto val = lowerMutatingAsValue(*mc);
            std::string nv = fresh(id->name);
            subst[id->name] = nv;
            return makeLet(nv, std::move(val), cont());
        }
    }
    if (auto* re = std::get_if<ast::ReturnExpr>(&e->kind)) {
        // `return X if cond` (ReturnExpr wrapping a TrailingIf): return
        // only when cond holds, otherwise fall through to the rest.
        if (auto* ti = std::get_if<ast::TrailingIf>(&re->value->kind)) {
            // Sequenced for the same reason as the TrailingIf case above.
            auto c = lower(ti->condition);
            auto retX = std::make_unique<Expr>();
            retX->node = Return{slotReturn(lower(ti->expr))};
            auto rest = cont();
            return matchBool(std::move(c), std::move(retX), std::move(rest));
        }
        auto ex = std::make_unique<Expr>();
        ex->node = Return{slotReturn(lower(re->value))};
        return ex;
    }
    if (auto* ie = std::get_if<ast::IfExpr>(&e->kind)) {
        std::function<ExprPtr()> branchEnd = [&]() -> ExprPtr { return cont(); };
        auto branch = [&](const std::vector<ast::ExprPtr>& bb) {
            auto snap = subst;
            auto r = lowerLoopBodyFrom(bb, 0, loopFn, mutVars, branchEnd);
            subst = snap;
            return r;
        };
        auto fallthrough = [&]() {
            auto snap = subst;
            auto r = cont();
            subst = snap;
            return r;
        };
        // The names an `if let` binds stay visible through the body and the
        // rest of the iteration it continues with.
        return lowerIf(*ie, branch, fallthrough);
    }
    if (auto* me = std::get_if<ast::MatchExpr>(&e->kind)) {
        if (me->subjectBinding) {
            throw LowerError(diag::Code::MatchBinderInLoop);
        }
        std::function<ExprPtr()> armEnd = [&]() -> ExprPtr { return cont(); };
        return lowerMatch(*me, [&](const ast::ExprPtr& arm) {
            return lowerLoopArmU(arm, loopFn, mutVars, armEnd);
        });
    }
    // A receive in a loop body — the imperative server shape
    // `loop do receive do :inc => n = n + 1 ... end end`. Like a match,
    // each clause (and the `after` branch) continues with the rest of the
    // loop body, so an assignment in an arm threads into the next
    // iteration instead of being lowered as a free-standing expression.
    if (auto* re = std::get_if<ast::ReceiveExpr>(&e->kind)) {
        std::function<ExprPtr()> armEnd = [&]() -> ExprPtr { return cont(); };
        Receive r;
        std::vector<Binding> constants;
        if (re->senderBinding) {
            r.senderVar = *re->senderBinding;
        }
        for (const auto& cl : re->clauses) {
            auto snap = subst;
            if (re->senderBinding) {
                subst[*re->senderBinding] = *re->senderBinding;
            }
            ReceiveClause rc;
            lowerReceivePattern(cl, constants, rc);
            rc.body = lowerLoopArmU(cl.body, loopFn, mutVars, armEnd);
            subst = snap;
            r.clauses.push_back(std::move(rc));
        }
        if (re->timeout) {
            r.timeout = lowerReceiveTimeout(*re->timeout);
            auto snap = subst;
            r.afterBody =
                re->afterBody ? lowerLoopArmU(*re->afterBody, loopFn, mutVars, armEnd) : armEnd();
            subst = snap;
        }
        auto ex = std::make_unique<Expr>();
        ex->node = std::move(r);
        return wrapLets(constants, std::move(ex));
    }
    if (auto* le2 = std::get_if<ast::LoopExpr>(&e->kind)) {
        return lowerLoopCore(le2->body, nullptr, false, [&] { return cont(); }, &le2->counter);
    }
    if (auto* we2 = std::get_if<ast::WhileExpr>(&e->kind)) {
        return lowerLoopCore(we2->body, &we2->condition, false, [&] { return cont(); });
    }
    if (auto* te = std::get_if<ast::TryingExpr>(&e->kind)) {
        TryCatch tc;
        auto snapBeforeTry = subst;
        tc.body = lowerLoopBodyFrom(te->body, 0, loopFn, mutVars, onEnd);
        // Restore subst so rescue clauses reference pre-try variable names
        subst = snapBeforeTry;
        auto& rescue = te->rescue;
        if (rescue.isInlineReturn) {
            MatchClause c;
            c.patterns.push_back(wildPat());
            auto retExpr = std::make_unique<Expr>();
            retExpr->node = Return{slotReturn(lower(rescue.inlineReturnExpr))};
            c.body = std::move(retExpr);
            tc.clauses.push_back(std::move(c));
        } else if (rescue.isCatchAll) {
            MatchClause c;
            if (rescue.catchAllParam.empty()) {
                c.patterns.push_back(wildPat());
            } else {
                auto p = std::make_unique<Pattern>();
                p->kind = PatKind::Var;
                p->name = rescue.catchAllParam;
                subst[rescue.catchAllParam] = rescue.catchAllParam;
                c.patterns.push_back(std::move(p));
            }
            c.body = lowerLoopBodyFrom(rescue.catchAllBody, 0, loopFn, mutVars, onEnd);
            tc.clauses.push_back(std::move(c));
        } else {
            std::vector<MatchClause> rclauses;
            for (const auto& clause : rescue.clauses) {
                MatchClause mc;
                if (!clause.patterns.empty()) {
                    mc.patterns.push_back(lowerPattern(clause.patterns[0]));
                } else {
                    mc.patterns.push_back(wildPat());
                }
                mc.guard = withTypeGuards(clause.guard ? lower(*clause.guard) : nullptr);
                mc.body = clause.body
                              ? lowerLoopArmU(clause.body, loopFn, mutVars, [&] { return cont(); })
                              : cont();
                // Each arm is an independent scope: without the reset the
                // next arm's continuation references this arm's loop-var
                // rebindings (`unbound variable` from erlc). Mirrors the
                // per-arm reset in lowerBodyFrom's trying path.
                subst = snapBeforeTry;
                rclauses.push_back(std::move(mc));
            }
            tc.clauses = expandRescueGuards(std::move(rclauses));
        }
        auto ex = std::make_unique<Expr>();
        ex->node = std::move(tc);
        return ex;
    }
    return lowerStatementThen(e, cont);
}

// A single match-arm body in loop context (a `do` block is a statement
// list; a bare expr is one statement), continuing with `armEnd`.
auto Lowering::lowerLoopArmU(
    const ast::ExprPtr& arm,
    const std::string& loopFn,
    const std::vector<std::string>& mutVars,
    const std::function<ExprPtr()>& armEnd) -> ExprPtr {
    if (auto* be = std::get_if<ast::BlockExpr>(&arm->kind)) {
        return lowerLoopBodyFrom(be->body, 0, loopFn, mutVars, armEnd);
    }
    if (std::holds_alternative<ast::BreakExpr>(arm->kind)) {
        return loopExit(loopFn, mutVars);
    }
    if (std::holds_alternative<ast::NextExpr>(arm->kind)) {
        return tailCall(loopFn, mutVars);
    }
    if (auto* ti = std::get_if<ast::TrailingIf>(&arm->kind)) {
        if (auto ctrl = loopControl(ti->expr, loopFn, mutVars)) {
            // armEnd() rebinds mutated vars — lower the condition first.
            auto c = lower(ti->condition);
            auto rest = armEnd();
            return matchBool(std::move(c), std::move(ctrl), std::move(rest));
        }
    }
    if (auto* re = std::get_if<ast::ReturnExpr>(&arm->kind)) {
        if (auto* ti = std::get_if<ast::TrailingIf>(&re->value->kind)) {
            auto c = lower(ti->condition);
            auto retX = std::make_unique<Expr>();
            retX->node = Return{slotReturn(lower(ti->expr))};
            auto rest = armEnd();
            return matchBool(std::move(c), std::move(retX), std::move(rest));
        }
        auto ex = std::make_unique<Expr>();
        ex->node = Return{slotReturn(lower(re->value))};
        return ex;
    }
    if (auto* ae = std::get_if<ast::AssignExpr>(&arm->kind)) {
        return bindAssignment(arm, *ae, armEnd);
    }
    if (auto* mc = std::get_if<ast::DotCall>(&arm->kind); mc && mc->mutating && mc->receiver) {
        if (auto* id = std::get_if<ast::Identifier>(&mc->receiver->kind)) {
            auto val = lowerMutatingAsValue(*mc);
            std::string nv = fresh(id->name);
            subst[id->name] = nv;
            return makeLet(nv, std::move(val), armEnd());
        }
    }
    return lowerStatementThen(arm, armEnd);
}

// Lower a mutating `x.name!(args)` as the VALUE it rebinds x to (the
// non-mutating function result).
auto Lowering::lowerMutatingAsValue(const ast::DotCall& mc) -> ExprPtr {
    m_lowerMutatingAsValue = true;
    auto r = lowerDotCall(mc);
    m_lowerMutatingAsValue = false;
    return r;
}

auto Lowering::bindAssignment(
    const ast::ExprPtr& statement,
    const ast::AssignExpr& assignment,
    const std::function<ExprPtr()>& rest) -> ExprPtr {
    std::vector<Binding> hoisted;
    const auto assigned = hoistNestedAssignments(statement, hoisted);
    auto value = lowerAssignmentValue(assignment);
    for (const auto& [name, renamed] : assigned) {
        subst[name] = renamed;
    }
    const auto ssa = fresh(assignment.name);
    subst[assignment.name] = ssa;
    return wrapLets(hoisted, makeLet(ssa, std::move(value), rest()));
}

auto Lowering::lowerAssignmentValue(const ast::AssignExpr& assignment) -> ExprPtr {
    if (assignment.path.empty()) {
        return lower(assignment.value);
    }
    if (assignment.path.size() != 1) {
        throw LowerError(diag::Code::NestedRecordFieldAssignment);
    }
    std::vector<Binding> binds;
    auto value = atomize(assignment.value, binds);
    auto updated = callE(
        runtime::kTypes, "updateRecord", 3,
        three(
            var(currentName(assignment.name)), lit(LitKind::Atom, assignment.path.front()),
            std::move(value)));
    return wrapLets(binds, std::move(updated));
}

// `IO.printLine(x = 41)`, `sender.send(total = total + i)`: an assignment is
// an expression whose value is the one assigned, but a fresh SSA name bound
// inside the call would be out of scope for every statement after it, so
// lowering had no form for it at all ("unimplemented expr node AssignExpr",
// kexhq/kex#614). One reached through operands only (ast::forEachOperand,
// the right of `&&`/`||` excepted) is bound
// ahead of its statement instead, its value seeing the assignments before
// it; lowering the node itself then switches the variable to that name, so
// what the statement evaluates after it sees the new value, and what before
// it the old. One in a block, a branch or the right of `&&`/`||` is not
// hoisted: it may run any number of times, or not at all.
auto Lowering::hoistNestedAssignments(const ast::ExprPtr& statement, std::vector<Binding>& binds)
    -> std::vector<std::pair<std::string, std::string>> {
    std::vector<const ast::AssignExpr*> found;
    std::function<void(const ast::ExprPtr&)> visit = [&](const ast::ExprPtr& e) {
        ast::forEachOperand(*e, visit, /*shortCircuit=*/false);
        if (const auto* assignment = std::get_if<ast::AssignExpr>(&e->kind)) {
            found.push_back(assignment);
        }
    };
    // The statement's own children: a statement that IS an assignment is
    // lowered as one before it gets here.
    ast::forEachOperand(*statement, visit, /*shortCircuit=*/false);
    std::vector<std::pair<std::string, std::string>> assigned;
    if (found.empty()) {
        return assigned;
    }
    const auto before = subst;
    for (const auto* assignment : found) {
        auto value = lowerAssignmentValue(*assignment);
        auto ssa = fresh(assignment->name);
        binds.push_back({ssa, std::move(value)});
        subst[assignment->name] = ssa;
        hoistedAssignments[assignment] = ssa;
        assigned.emplace_back(assignment->name, ssa);
    }
    subst = before;
    return assigned;
}

auto Lowering::lowerStatementThen(
    const ast::ExprPtr& statement,
    const std::function<ExprPtr()>& rest,
    const std::function<ExprPtr(ExprPtr)>& finish) -> ExprPtr {
    std::vector<Binding> hoisted;
    const auto assigned = hoistNestedAssignments(statement, hoisted);
    auto value = lower(statement);
    for (const auto& [name, ssa] : assigned) {
        subst[name] = ssa;
    }
    if (!rest) {
        return wrapLets(hoisted, finish ? finish(std::move(value)) : std::move(value));
    }
    auto after = rest();
    return wrapLets(hoisted, makeLet(fresh("S"), std::move(value), std::move(after)));
}

// Lower a `loop`/`while` to a LetRec threading its mutable state.
// `restIsLast`: the loop is the last statement (its result is the value).
// `mkRest`: produces the continuation after the loop (with the extracted
// state already in subst) — for a top-level loop this is the rest of the
// enclosing body; for a NESTED loop it's the rest of the OUTER loop body
// (so it tail-calls the outer loop).
auto Lowering::lowerLoopCore(
    const std::vector<ast::ExprPtr>& loopBody,
    const ast::ExprPtr* cond,
    bool restIsLast,
    const std::function<ExprPtr()>& mkRest,
    const std::optional<std::string>* counterVar) -> ExprPtr {
    std::unordered_set<std::string> mset;
    collectBodyMutated(loopBody, mset);
    std::vector<std::string> mutVars;
    for (const auto& v : mset) {
        if (subst.count(v)) {
            mutVars.push_back(v);
        }
    }
    std::sort(mutVars.begin(), mutVars.end());

    std::string loopFn = "__loop" + std::to_string(counter++);
    if (restIsLast) {
        lastLoops.insert(loopFn);
    }
    // A named `loop do |i|` counter becomes an extra loop-carried slot,
    // starting at 0 and bumped by every tail call. It exists only for the
    // duration of the loop, so it is never rebound afterwards.
    std::string ctr;
    if (counterVar && *counterVar && !names::isWildcard(**counterVar)) {
        ctr = **counterVar;
        mutVars.erase(std::remove(mutVars.begin(), mutVars.end(), ctr), mutVars.end());
        mutVars.push_back(ctr);
        loopCounters[loopFn] = ctr;
    }
    std::vector<ExprPtr> initArgs;
    for (const auto& v : mutVars) {
        initArgs.push_back(v == ctr && !ctr.empty() ? litInt(0) : var(currentName(v)));
    }

    auto snap = subst;
    for (const auto& v : mutVars) {
        subst[v] = v;
    }
    // Condition and false-exit state use the ENTRY bindings.
    ExprPtr condExpr = cond ? lower(*cond) : nullptr;
    ExprPtr falseState = cond ? loopExit(loopFn, mutVars) : nullptr;
    ExprPtr inner = lowerLoopBodyFrom(
        loopBody, 0, loopFn, mutVars, [&]() -> ExprPtr { return tailCall(loopFn, mutVars); });
    if (cond) {
        inner = matchBool(std::move(condExpr), std::move(inner), std::move(falseState));
    }
    subst = snap;

    LetRec lr;
    lr.name = loopFn;
    lr.params = mutVars;
    lr.funBody = std::move(inner);
    auto callLoop = std::make_unique<Expr>();
    callLoop->node = Call{"", loopFn, (int)mutVars.size(), std::move(initArgs), false};

    if (mutVars.empty() || restIsLast) {
        lr.contBody =
            restIsLast ? std::move(callLoop) : makeLet(fresh("S"), std::move(callLoop), mkRest());
    } else {
        std::string resVar = fresh("LR");
        // Capture extracted names BEFORE mkRest() (which may itself lower a
        // loop that reassigns subst[v]).
        std::vector<std::string> boundNames;
        for (size_t k = 0; k < mutVars.size(); k++) {
            // The counter slot is loop-local: leave it out of subst so it
            // is not visible (or bound) after the loop.
            if (!ctr.empty() && mutVars[k] == ctr) {
                boundNames.emplace_back();
                continue;
            }
            std::string nv = fresh(mutVars[k]);
            subst[mutVars[k]] = nv;
            boundNames.push_back(nv);
        }
        auto rest = mkRest();
        ExprPtr chained = std::move(rest);
        if (mutVars.size() == 1) {
            if (!boundNames[0].empty()) {
                chained = makeLet(boundNames[0], var(resVar), std::move(chained));
            }
        } else {
            // Only unpack the loop-carried slots the continuation actually
            // reads: an `element/2` bound to a dead name makes erlc warn
            // that the call's result is ignored (loop counters hit this
            // constantly, since they're live only inside the loop).
            for (size_t k = mutVars.size(); k-- > 0;) {
                if (boundNames[k].empty()) {
                    continue;
                }
                if (!mentionsVar(*chained, boundNames[k])) {
                    continue;
                }
                chained = makeLet(
                    boundNames[k], fieldGet(var(resVar), static_cast<int>(k) + 1),
                    std::move(chained));
            }
        }
        lr.contBody = makeLet(resVar, std::move(callLoop), std::move(chained));
    }
    auto e = std::make_unique<Expr>();
    e->node = std::move(lr);
    return e;
}

// Top-level loop statement: continuation is the rest of the enclosing body.
auto Lowering::lowerLoopStmt(
    const std::vector<ast::ExprPtr>& loopBody,
    const ast::ExprPtr* cond,
    const std::vector<ast::ExprPtr>& outer,
    size_t outerStart,
    const std::optional<std::string>* counterVar) -> ExprPtr {
    bool restIsLast = (outerStart + 1 >= outer.size());
    return lowerLoopCore(
        loopBody, cond, restIsLast, [&] { return lowerBodyFrom(outer, outerStart + 1); },
        counterVar);
}

// A bare call to a name `using` imported from a separately compiled
// module, lowered exactly as its qualified spelling `M.name(...)` is.
auto Lowering::lowerExternalImportCall(const ast::FunctionCall& n, const std::string& qualKey)
    -> ExprPtr {
    const auto owner = qualKey.substr(0, qualKey.rfind('.'));
    const auto atom = externalModules->nameToAtom.at(owner);
    // The overload the checker selected says which parameters there are, and,
    // when no value tells it from its siblings, which function runs: through
    // the whole function the first answered every call (kexhq/kex#1495).
    const auto* selected = hir ? hir->selectedSignatureOf(n) : nullptr;
    const auto beamFn = externalModules->exportToBeamFn.at(qualKey);
    std::vector<Binding> binds;
    std::vector<ExprPtr> args;
    // The interface's table is keyed by name alone and holds one overload's,
    // so a labelled `send(env, path, from: dir)` beside a longer `send` with
    // a `headers:` ran the longer one, `headers` filled with None
    // (kexhq/kex#740, a return of #433 across units).
    const auto* exportedNames = [&]() -> const std::vector<std::string>* {
        const auto found = externalModules->exportParamNames.find(qualKey);
        return found == externalModules->exportParamNames.end() ? nullptr : &found->second;
    }();
    const auto* paramNames =
        selected && !selected->paramNames.empty() ? &selected->paramNames : exportedNames;
    // Its defaults, when the interface's are that overload's.
    const auto* defaults = [&]() -> const std::vector<std::string>* {
        const auto found = externalModules->exportDefaults.find(qualKey);
        return found != externalModules->exportDefaults.end() && paramNames &&
                       found->second.size() == paramNames->size()
                   ? &found->second
                   : nullptr;
    }();
    if (!n.namedArgs.empty()) {
        if (!paramNames) {
            throw LowerError(diag::Code::NamedArgsUnknownExternalParams, {{"function", qualKey}});
        }
        const auto& pnames = *paramNames;
        args.resize(pnames.size());
        for (const auto& [an, av] : n.namedArgs) {
            for (size_t i = 0; i < pnames.size(); i++) {
                if (pnames[i] == an) {
                    args[i] = atomize(av, binds);
                    break;
                }
            }
        }
        std::vector<ExprPtr> positional;
        for (const auto& a : n.args) {
            positional.push_back(atomize(a, binds));
        }
        if (n.block) {
            positional.push_back(atomize(*n.block, binds));
        }
        size_t next = 0;
        for (auto& p : positional) {
            while (next < args.size() && args[next]) {
                next++;
            }
            if (next >= args.size()) {
                break;
            }
            args[next] = std::move(p);
        }
        if (defaults) {
            fillOmittedArguments(*defaults, args);
        }
        for (auto& a : args) {
            if (!a) {
                a = lit(LitKind::None, "none");
            }
        }
    } else {
        for (const auto& a : n.args) {
            args.push_back(atomize(a, binds));
        }
        if (n.block) {
            args.push_back(atomize(*n.block, binds));
        }
        // Fewer arguments than parameters: the rest are the callee's
        // defaults, which only its interface knows.
        if (defaults && args.size() < paramNames->size()) {
            args.resize(paramNames->size());
            fillOmittedArguments(*defaults, args);
        }
    }
    const int ar = static_cast<int>(args.size());
    if (auto overload = overloadCallExpr(selected, atom, args)) {
        return wrapLets(binds, std::move(overload));
    }
    return wrapLets(binds, externalCallExpr(qualKey, atom, beamFn, ar, std::move(args)));
}

} // namespace kex::ir
