#include "clause_tests.hxx"
#include "../primitives.hxx"
#include "../walk.hxx"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace kex::ir {

namespace {

template <typename Node>
auto exprOf(Node node) -> ExprPtr {
    auto e = std::make_unique<Expr>();
    e->node = std::move(node);
    return e;
}

auto patternOf(PatKind kind, std::string name = {}) -> PatternPtr {
    auto p = std::make_unique<Pattern>();
    p->kind = kind;
    p->name = std::move(name);
    return p;
}

// `second` where `first` is true: it is not asked otherwise.
auto both(ExprPtr first, ExprPtr second) -> ExprPtr {
    Match match;
    match.subjects.push_back(std::move(first));
    MatchClause pass;
    auto yes = patternOf(PatKind::Lit);
    yes->litKind = LitKind::Bool;
    yes->litBool = true;
    pass.patterns.push_back(std::move(yes));
    pass.body = std::move(second);
    MatchClause fail;
    fail.patterns.push_back(patternOf(PatKind::Wild));
    fail.body = exprOf(Lit{LitKind::Bool, "false", false});
    match.clauses.push_back(std::move(pass));
    match.clauses.push_back(std::move(fail));
    return exprOf(std::move(match));
}

auto takesAnything(const MatchClause& clause) -> bool {
    return !clause.guard &&
           std::all_of(clause.patterns.begin(), clause.patterns.end(), [](const PatternPtr& p) {
               return p->kind == PatKind::Var || p->kind == PatKind::Wild;
           });
}

// Whether `e` calls the runtime, which the VM does not allow in a guard: the
// test for an open record type looks its fields up there.
auto callsRuntime(const ExprPtr& e) -> bool {
    const auto* call = std::get_if<Call>(&e->node);
    return (call && !primitives::isBuiltIn(call->module)) || anyChild(*e, callsRuntime);
}

auto expand(FunDef& function) -> void {
    FunClause whole;
    Match choice;
    choice.guards = GuardExpansion::Source;
    for (int i = 0; i < function.arity; ++i) {
        const auto name = "_ir_clauseArg" + std::to_string(i);
        whole.params.push_back(patternOf(PatKind::Var, name));
        choice.subjects.push_back(exprOf(Var{name}));
    }
    // What every clause returns alike, the function does. What it takes is any
    // value: the tests are there to tell them apart.
    std::optional<Type> result;
    for (auto& written : function.clauses) {
        result = !result || *result == written.result ? written.result : Type{};
        MatchClause clause;
        clause.patterns = std::move(written.params);
        clause.guard = std::move(written.guard);
        if (written.test) {
            clause.guard = clause.guard ? both(std::move(*clause.guard), std::move(*written.test))
                                        : std::move(*written.test);
        }
        clause.body = std::move(written.body);
        choice.clauses.push_back(std::move(clause));
    }
    // No clause fits: the failure of any function (Emitter::emitFunction).
    if (!takesAnything(choice.clauses.back())) {
        MatchClause none;
        for (int i = 0; i < function.arity; ++i) {
            none.patterns.push_back(patternOf(PatKind::Wild));
        }
        std::vector<ExprPtr> reason;
        reason.push_back(exprOf(Lit{LitKind::Atom, "function_clause"}));
        none.body =
            exprOf(Call{primitives::kModule, primitives::kFail, 1, std::move(reason), false});
        choice.clauses.push_back(std::move(none));
    }
    whole.body = exprOf(std::move(choice));
    whole.result = result.value_or(Type{});
    function.clauses.clear();
    function.clauses.push_back(std::move(whole));
}

} // namespace

auto expandClauseTests(Module& module) -> void {
    for (auto& function : module.functions) {
        if (std::any_of(function.clauses.begin(), function.clauses.end(), [](const auto& clause) {
                return clause.test || (clause.guard && callsRuntime(*clause.guard));
            })) {
            expand(function);
        }
    }
}

} // namespace kex::ir
