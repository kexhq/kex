// The type of an expression, by kind (TypeChecker::inferExpr): conditions, matches, loops and early exits.
#include "typechecker.hxx"
#include "analyzer.hxx"
#include "typechecker_internal.hxx"
#include "../ast/walk.hxx"
#include <algorithm>
#include <functional>
#include <utility>

namespace kex::semantic {

using namespace kex::semantic::detail;

namespace {

// Whether `body` can leave the loop it is the body of: a `break` of its own, not one of a loop
// nested in it, nor one in a block it passes on (`each do … break … end` leaves the `each`).
auto breaksOut(const std::vector<ast::ExprPtr>& body) -> bool {
    std::function<bool(const ast::Expr&)> breaks = [&](const ast::Expr& expr) {
        if (std::holds_alternative<ast::BreakExpr>(expr.kind)) {
            return true;
        }
        if (std::holds_alternative<ast::LoopExpr>(expr.kind) ||
            std::holds_alternative<ast::WhileExpr>(expr.kind) ||
            std::holds_alternative<ast::Lambda>(expr.kind)) {
            return false;
        }
        bool found = false;
        ast::forEachChild(
            expr, [&](const ast::ExprPtr& child) { found = found || breaks(*child); });
        return found;
    };
    return std::any_of(
        body.begin(), body.end(), [&](const ast::ExprPtr& e) { return e && breaks(*e); });
}

} // namespace

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::IfExpr& node) -> TypePtr {
    const auto expected = std::exchange(m_branchExpectation, nullptr);
    if (node.letPattern) {
        // `if let Pattern = expr` — infer scrutinee, bind pattern vars in a scope covering only the
        // then-body (already scoped in resolve pass). Skip Bool check — it's a pattern match.
        auto scrutinee = node.condition ? inferExpr(*node.condition) : nullptr;
        pushScope();
        if (node.letPattern) {
            bindPatternVars(*node.letPattern, scrutinee);
        }
    } else if (node.condition) {
        checkCondition(*node.condition, diag::Code::IfConditionNotBool);
    }
    // A branch that exits the function produces nothing for the conditional to agree with, so it
    // must not drive the result type. Each branch has a scope of its own (#999); the `if let`
    // then-branch shares the one its pattern binds into.
    const auto target = node.elseBody ? branchCheckTarget(expected) : nullptr;
    auto branchBodyType = [&](const std::vector<ast::ExprPtr>& body, bool scoped) {
        auto inferred = scoped ? inferScopedBody(body, target) : inferBody(body, target);
        return alwaysReturns(body) ? Type::never() : inferred;
    };
    const auto branchOf = [&](const std::vector<ast::ExprPtr>& body, bool scoped) {
        const auto* value = body.empty() ? nullptr : body.back().get();
        return Branch{branchBodyType(body, scoped), value ? value->location : expr.location, value};
    };
    // Variables made from here on are the branches' own (fillBranchHoles).
    const int firstOwnVar = m_nextTypeVar;
    std::vector<Branch> branches;
    branches.push_back(branchOf(node.thenBody, !node.letPattern));
    if (node.letPattern) {
        popScope();
    }
    for (const auto& [cond, body] : node.elifs) {
        if (cond) {
            checkCondition(*cond, diag::Code::ElifConditionNotBool);
        }
        branches.push_back(branchOf(body, true));
    }
    if (node.elseBody) {
        branches.push_back(branchOf(*node.elseBody, true));
    }
    // With no `else` the conditional has no value (#809): it may produce nothing at all, so it
    // cannot hand its then-branch's type to the block it closes. `if done? ... return Error(e) ...
    // end` is not a Result-valued expression. It is Void, not Never: Never fits every type, so a
    // declared `-> Integer` body ending in one was accepted and returned None or :ok at run time.
    if (!node.elseBody) {
        return Type::voidType();
    }
    return joinBranches(branches, target, firstOwnVar);
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::ThenElseExpr& node) -> TypePtr {
    const auto expected = std::exchange(m_branchExpectation, nullptr);
    if (node.condition) {
        checkCondition(*node.condition, diag::Code::ThenElseConditionNotBool);
    }
    // Variables made from here on are the branches' own (fillBranchHoles).
    const int firstOwnVar = m_nextTypeVar;
    std::vector<Branch> branches;
    if (node.thenExpr) {
        branches.push_back(
            {inferValue(*node.thenExpr, branchCheckTarget(expected)), node.thenExpr->location,
             node.thenExpr.get()});
    }
    if (node.elseExpr) {
        branches.push_back(
            {inferValue(*node.elseExpr, branchCheckTarget(expected)), node.elseExpr->location,
             node.elseExpr.get()});
    }
    return joinBranches(branches, branchCheckTarget(expected), firstOwnVar);
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::TrailingIf& node) -> TypePtr {
    if (node.condition) {
        checkCondition(*node.condition, diag::Code::IfConditionNotBool);
    }
    // `expr if cond` is a guarded STATEMENT: when the guard is false nothing is produced, so it
    // cannot hand its expression's type to the block it closes. `return Ok(x) if done?` is the
    // shape that matters — it must not make its branch look like it yields a Result. It is Void,
    // not Never, for the same reason as an `if` without `else` (#809).
    if (node.expr) {
        inferExpr(*node.expr);
        return Type::voidType();
    }
    return Type::unknown();
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::MatchExpr& node) -> TypePtr {
    const auto expected = std::exchange(m_branchExpectation, nullptr);
    TypePtr subjectType = node.subject ? inferExpr(*node.subject) : Type::unknown();
    // Variables made from here on are the branches' own (fillBranchHoles).
    const int firstOwnVar = m_nextTypeVar;
    std::vector<Branch> arms;
    // A later arm's variable takes only what the earlier unguarded arms left: after `Request { path
    // } => …`, `text` on a `String | Request` is a String. It narrows only while every earlier
    // arm's members are known (unionMembersTaken).
    const auto shape = expandTypeAliases(resolve(subjectType));
    const auto* subjectUnion = std::get_if<UnionType>(&shape->kind);
    const auto memberNames =
        subjectUnion ? unionMemberNames(subjectType) : std::vector<std::string>{};
    std::vector<bool> taken(memberNames.size(), false);
    bool takenKnown = subjectUnion && memberNames.size() == subjectUnion->members.size();
    const auto leftOver = [&]() -> TypePtr {
        if (!takenKnown) {
            return subjectType;
        }
        TypePtr rest = Type::never();
        for (std::size_t i = 0; i < taken.size(); ++i) {
            if (!taken[i]) {
                rest = std::holds_alternative<NeverType>(rest->kind)
                           ? subjectUnion->members[i]
                           : unionOf(rest, subjectUnion->members[i]);
            }
        }
        // Nothing left means the arm is unreachable: leave its variable the whole type rather than
        // invent a Never.
        return std::holds_alternative<NeverType>(rest->kind) ? subjectType : rest;
    };
    for (const auto& clause : node.clauses) {
        pushScope();
        if (node.subjectBinding) {
            defineVar(*node.subjectBinding, subjectType);
        }
        for (const auto& pat : clause.patterns) {
            if (pat) {
                checkPatternArity(*pat);
                const bool variable = std::holds_alternative<ast::VarPattern>(pat->kind);
                bindPatternVars(*pat, variable ? leftOver() : subjectType);
                noteFormOnlyTypePattern(*pat, subjectType);
            }
        }
        if (takenKnown && !(clause.guard && *clause.guard)) {
            for (const auto& pat : clause.patterns) {
                const auto armTakes =
                    pat ? unionMembersTaken(*pat, memberNames, subjectType) : std::nullopt;
                if (!armTakes) {
                    takenKnown = false;
                    break;
                }
                for (std::size_t i = 0; i < taken.size(); ++i) {
                    taken[i] = taken[i] || (*armTakes)[i];
                }
            }
        }
        if (clause.guard && *clause.guard) {
            checkCondition(**clause.guard, diag::Code::GuardNotBool);
        }
        if (clause.body) {
            // An arm that exits the function produces nothing for the match to agree with: it drops
            // out of the join as Never.
            auto armType = inferValue(*clause.body, branchCheckTarget(expected));
            arms.push_back(
                {alwaysReturns(*clause.body) ? Type::never() : armType, clause.body->location,
                 clause.body.get()});
        }
        popScope();
    }
    if (!checkMatchExhaustiveness(node, subjectType, expr.location) &&
        !checkUnionCoverage(node, subjectType, expr.location) &&
        !checkTypePatternCoverage(node, subjectType, expr.location)) {
        checkPatternMatrix(node, subjectType, expr.location);
    }
    return joinBranches(arms, branchCheckTarget(expected), firstOwnVar);
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::ReceiveExpr& node) -> TypePtr {
    TypePtr resultType = Type::unknown();
    for (const auto& clause : node.clauses) {
        pushScope();
        if (node.senderBinding) {
            defineVar(*node.senderBinding, Type::named("Process", {Type::unknown()}));
        }
        for (const auto& pattern : clause.patterns) {
            if (pattern) {
                checkPatternArity(*pattern);
                bindPatternVars(*pattern);
            }
        }
        if (clause.guard && *clause.guard) {
            checkCondition(**clause.guard, diag::Code::GuardNotBool);
        }
        if (clause.body) {
            auto arm = resolve(inferExpr(*clause.body));
            if (std::holds_alternative<UnknownType>(resolve(resultType)->kind)) {
                resultType = arm;
            }
        }
        popScope();
    }
    // `after timeout:` waits a Duration or Integer milliseconds: anything else (`Just(70)`,
    // `"kex"`) checked clean, then BEAM raised `timeout_value` and the walker never woke.
    if (node.timeout && *node.timeout) {
        if (const auto waited = resolve(inferExpr(**node.timeout));
            isConcreteValue(waited) && !argMatchesParam(waited, Type::integer()) &&
            !isTimeoutType(waited)) {
            error(
                diag::Code::AfterTimeoutNotInteger, (*node.timeout)->location,
                {{"type", typeToString(waited)}});
        }
    }
    if (node.afterBody && *node.afterBody) {
        pushScope();
        auto after = resolve(inferExpr(**node.afterBody));
        popScope();
        if (std::holds_alternative<UnknownType>(resolve(resultType)->kind)) {
            resultType = after;
        }
    }
    return resultType;
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::LoopExpr& node) -> TypePtr {
    pushScope();
    if (node.counter && *node.counter != "_") {
        defineVar(*node.counter, Type::integer());
    }
    inferBody(node.body);
    popScope();
    // A loop a `break` leaves answers nothing; only one without never returns. As `Never` it fitted
    // everywhere, and `end .printLine(…)` on the next line was let through.
    return breaksOut(node.body) ? Type::voidType() : Type::never();
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::WhileExpr& node) -> TypePtr {
    if (node.condition) {
        checkCondition(*node.condition, diag::Code::WhileConditionNotBool);
    }
    inferScopedBody(node.body);
    return Type::voidType();
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::BreakExpr&) -> TypePtr {
    // Leaves the loop: no value reaches what follows (decision 9).
    return Type::never();
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::NextExpr&) -> TypePtr {
    // Leaves the loop: no value reaches what follows (decision 9).
    return Type::never();
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::ReturnExpr& node) -> TypePtr {
    auto value = node.value ? inferExpr(*node.value) : Type::voidType();
    // `return x if cond` is a ReturnExpr around TrailingIf{x, cond}. As a statement the guard
    // yields nothing, but when it holds the function leaves with x, so x's type is what the clause
    // is answered with (kexhq/kex#723).
    auto leavesWith = value;
    if (const auto* guarded =
            node.value ? std::get_if<ast::TrailingIf>(&node.value->kind) : nullptr;
        guarded && guarded->expr) {
        if (const auto found = m_typeMap.find(guarded->expr.get()); found != m_typeMap.end()) {
            leavesWith = found->second;
        }
    }
    if (m_clauseReturns && m_blockDepth == m_clauseTriesDepth) {
        m_clauseReturns->push_back({&expr, leavesWith});
    }
    return value;
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::BlockExpr& node) -> TypePtr {
    return inferBody(node.body, std::exchange(m_branchExpectation, nullptr));
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::TryExpr& node) -> TypePtr {
    if (m_tryingBlockDepth >= 0 && m_blockDepth > m_tryingBlockDepth) {
        m_tryBelowBlock++;
    }
    auto operand = resolve(node.operand ? inferExpr(*node.operand) : Type::unknown());
    // In a function clause's own body, where no `trying` takes it.
    if (m_clauseTries && m_blockDepth == m_clauseTriesDepth && m_tryingBlockDepth != m_blockDepth) {
        m_clauseTries->push_back({expr.location, operand});
    }
    if (auto payload = tryPayload(operand)) {
        return payload;
    }
    if (isUndetermined(operand)) {
        return Type::unknown();
    }
    error(diag::Code::TryNotResultOrOptional, expr.location, {{"type", typeToString(operand)}});
    return Type::unknown();
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::TryingExpr& node) -> TypePtr {
    auto outerTryingDepth = m_tryingBlockDepth;
    auto outerTryBelowBlock = m_tryBelowBlock;
    m_tryingBlockDepth = m_blockDepth;
    m_tryBelowBlock = 0;
    auto bodyType = inferScopedBody(node.body);
    // A body that exits the function hands nothing to the `trying` expression, so it must not be
    // compared against the rescue arms.
    auto result = resolve(alwaysReturns(node.body) ? Type::never() : bodyType);
    // A block is a function boundary: a `.try` inside one becomes the BLOCK's result and never
    // reaches this rescue, so the body's type and the rescue's have no reason to agree — the rescue
    // is dead for that failure. `.try` is typed optimistically (payload only), which is what makes
    // the disagreement look real.
    const bool rescueUnreachable = m_tryBelowBlock > 0;
    m_tryingBlockDepth = outerTryingDepth;
    m_tryBelowBlock = outerTryBelowBlock;
    auto merge = [&](TypePtr candidate, const ast::Expr& /*arm*/) {
        candidate = resolve(candidate);
        bool resultPermissive =
            isUndetermined(result) || std::holds_alternative<NeverType>(result->kind);
        bool candidatePermissive =
            isUndetermined(candidate) || std::holds_alternative<NeverType>(candidate->kind);
        if (resultPermissive && !candidatePermissive) {
            result = candidate;
        } else if (
            !resultPermissive && !candidatePermissive && !rescueUnreachable &&
            !argMatchesParam(candidate, result) && !argMatchesParam(result, candidate)) {
            error(
                diag::Code::TryingRescueMismatch, expr.location,
                {{"body", typeToString(result)}, {"rescue", typeToString(candidate)}});
        }
    };
    checkRescue(node.rescue, nullptr, merge);
    return result;
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::SpawnExpr& node) -> TypePtr {
    inferScopedBody(node.body);
    // Process<Msg> — Msg is a fresh TypeVar that unification resolves against the declared
    // return-type annotation (e.g. -> Process<Counter>).
    return Type::named("Process", {freshTypeVar()});
}

} // namespace kex::semantic
