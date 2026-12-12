// The tail-returns pass moves the code after `let x = match … end` into the
// match's one arm that falls through. Each `Ok(value) => value` arm binds the
// same name, so without renaming, the arm of the second such `let` ends up
// nested in the first one's and rebinds `Value` there. The IR's names must
// stay unique within their scope: erlc read an outer alias of `Value` as the
// inner one, and tey passed its lock where its workspace belonged (#1084).

#include "ir/clone.hxx"
#include "ir/ir.hxx"
#include "ir/passes/tail_returns.hxx"
#include "ir/walk.hxx"

#include <iostream>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace kex::ir;

namespace {

auto expr(auto node) -> ExprPtr {
    auto e = std::make_unique<Expr>();
    e->node = std::move(node);
    return e;
}

auto ref(const std::string& name) -> ExprPtr {
    return expr(Var{name});
}

auto construct(const std::string& tag, PatternPtr arg) -> PatternPtr {
    auto p = std::make_unique<Pattern>();
    p->kind = PatKind::Construct;
    p->tag = tag;
    p->args.push_back(std::move(arg));
    return p;
}

auto bindVar(const std::string& name) -> PatternPtr {
    auto p = std::make_unique<Pattern>();
    p->kind = PatKind::Var;
    p->name = name;
    return p;
}

auto wild() -> PatternPtr {
    auto p = std::make_unique<Pattern>();
    p->kind = PatKind::Wild;
    return p;
}

// `match subject do Error(_) => return :failed; Ok(value) => value end`
auto okOrReturn(const std::string& subject) -> ExprPtr {
    Match match;
    match.subjects.push_back(ref(subject));
    MatchClause failed;
    failed.patterns.push_back(construct("Error", wild()));
    failed.body = expr(Return{expr(Lit{LitKind::Atom, "failed"})});
    match.clauses.push_back(std::move(failed));
    MatchClause ok;
    ok.patterns.push_back(construct("Ok", bindVar("Value")));
    ok.body = ref("Value");
    match.clauses.push_back(std::move(ok));
    return expr(std::move(match));
}

// Every binding made inside a scope that already binds that name.
auto nestedRebindings(const Expr& e, std::set<std::string> scope, std::vector<std::string>& out)
    -> void {
    if (const auto* let = std::get_if<Let>(&e.node)) {
        if (let->value) {
            nestedRebindings(*let->value, scope, out);
        }
        if (!scope.insert(let->name).second) {
            out.push_back(let->name);
        }
        if (let->body) {
            nestedRebindings(*let->body, scope, out);
        }
        return;
    }
    if (const auto* match = std::get_if<Match>(&e.node)) {
        for (const auto& subject : match->subjects) {
            nestedRebindings(*subject, scope, out);
        }
        for (const auto& clause : match->clauses) {
            std::set<std::string> bound;
            for (const auto& pattern : clause.patterns) {
                bindPattern(*pattern, bound);
            }
            auto inner = scope;
            for (const auto& name : bound) {
                if (!inner.insert(name).second) {
                    out.push_back(name);
                }
            }
            nestedRebindings(*clause.body, inner, out);
        }
        return;
    }
    forEachChild(e, [&](const ExprPtr& child) {
        if (child) {
            nestedRebindings(*child, scope, out);
        }
    });
}

auto countReturns(const Expr& e) -> int {
    int n = std::holds_alternative<Return>(e.node) ? 1 : 0;
    forEachChild(e, [&](const ExprPtr& child) {
        if (child) {
            n += countReturns(*child);
        }
    });
    return n;
}

} // namespace

auto main() -> int {
    // let context = okOrReturn(P)
    // let state = okOrReturn(Q)
    // use(context, state)
    std::vector<ExprPtr> args;
    args.push_back(ref("Context"));
    args.push_back(ref("State"));
    auto use = expr(Call{"", "use", 2, std::move(args), false});
    auto body =
        expr(Let{"Context", okOrReturn("P"), expr(Let{"State", okOrReturn("Q"), std::move(use)})});

    Module module;
    module.name = "tail_returns_test";
    FunClause clause;
    clause.params.push_back(bindVar("P"));
    clause.params.push_back(bindVar("Q"));
    clause.body = std::move(body);
    FunDef function;
    function.name = "roots";
    function.arity = 2;
    function.clauses.push_back(std::move(clause));
    module.functions.push_back(std::move(function));

    tailReturns(module);
    const auto& result = *module.functions[0].clauses[0].body;

    int failures = 0;
    if (const auto returns = countReturns(result); returns != 0) {
        std::cerr << "FAIL: " << returns << " return(s) left; the pass did not hoist\n";
        failures++;
    }
    std::vector<std::string> rebound;
    nestedRebindings(result, {"P", "Q"}, rebound);
    for (const auto& name : rebound) {
        std::cerr << "FAIL: `" << name << "` is bound again inside its own scope\n";
        failures++;
    }
    std::set<std::string> free;
    collectFree(result, {"P", "Q"}, free);
    if (free != std::set<std::string>{}) {
        for (const auto& name : free) {
            std::cerr << "FAIL: `" << name << "` is read where nothing binds it\n";
        }
        failures++;
    }
    if (failures == 0) {
        std::cout << "tail_returns_test: ok\n";
    }
    return failures == 0 ? 0 : 1;
}
