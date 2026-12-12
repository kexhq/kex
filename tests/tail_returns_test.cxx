// The tail-returns pass moves the code after `let x = match … end` into the
// match's one arm that falls through. Each `Ok(value) => value` arm binds the
// same name, so without renaming, the arm of the second such `let` ends up
// nested in the first one's and rebinds `Value` there. The IR's names must
// stay unique within their scope: erlc read an outer alias of `Value` as the
// inner one, and tey passed its lock where its workspace belonged (#1084).
//
// A failed `.try` leaves the function as a `return` does: the pass turns the
// throw a wrapper around the body catches into one, floats a `.try` out of
// the let values a constructor's arguments lower to, and leaves neither a
// throw nor a catch (#1075).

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

// `match subject do Error(e) => <e.try's throw>; Ok(value) => value end`,
// the shape a Result's `.try` lowers to.
auto tryOf(const std::string& subject, const std::string& value) -> ExprPtr {
    Match match;
    match.subjects.push_back(ref(subject));
    const std::string error = "E" + subject;
    MatchClause failed;
    failed.patterns.push_back(construct("Error", bindVar(error)));
    failed.body = expr(TryThrow{ref(error)});
    match.clauses.push_back(std::move(failed));
    MatchClause ok;
    ok.patterns.push_back(construct("Ok", bindVar(value)));
    ok.body = ref(value);
    match.clauses.push_back(std::move(ok));
    return expr(std::move(match));
}

auto constructOf(const std::string& tag, std::vector<ExprPtr> args) -> ExprPtr {
    return expr(Construct{tag, std::move(args)});
}

// Nodes of a kind left anywhere in `e`.
template <typename Node>
auto countOf(const Expr& e) -> int {
    int n = std::holds_alternative<Node>(e.node) ? 1 : 0;
    forEachChild(e, [&](const ExprPtr& child) {
        if (child) {
            n += countOf<Node>(*child);
        }
    });
    return n;
}

// The pass run over one function of `params` whose body is `body`, and
// what it left checked: no return, `.try` throw or catch left over, no name
// bound again in its own scope, none read unbound.
auto check(const std::string& label, std::vector<std::string> params, ExprPtr body) -> int {
    Module module;
    module.name = "tail_returns_test";
    FunClause clause;
    for (const auto& param : params) {
        clause.params.push_back(bindVar(param));
    }
    clause.body = std::move(body);
    FunDef function;
    function.name = label;
    function.arity = params.size();
    function.clauses.push_back(std::move(clause));
    module.functions.push_back(std::move(function));

    tailReturns(module);
    const auto& result = *module.functions[0].clauses[0].body;

    int failures = 0;
    const auto fail = [&](const std::string& why) {
        std::cerr << "FAIL (" << label << "): " << why << "\n";
        failures++;
    };
    if (const auto left = countOf<Return>(result); left != 0) {
        fail(std::to_string(left) + " return(s) left; the pass did not hoist");
    }
    if (countOf<TryThrow>(result) != 0 || countOf<TryCatch>(result) != 0) {
        fail("a `.try` still throws to a catch around the body");
    }
    const std::set<std::string> bound(params.begin(), params.end());
    std::vector<std::string> rebound;
    nestedRebindings(result, bound, rebound);
    for (const auto& name : rebound) {
        fail("`" + name + "` is bound again inside its own scope");
    }
    std::set<std::string> free;
    collectFree(result, bound, free);
    for (const auto& name : free) {
        fail("`" + name + "` is read where nothing binds it");
    }
    return failures;
}

} // namespace

auto main() -> int {
    int failures = 0;

    // let context = okOrReturn(P)
    // let state = okOrReturn(Q)
    // use(context, state)
    {
        std::vector<ExprPtr> args;
        args.push_back(ref("Context"));
        args.push_back(ref("State"));
        auto use = expr(Call{"", "use", 2, std::move(args), false});
        failures += check(
            "roots", {"P", "Q"},
            expr(
                Let{"Context", okOrReturn("P"),
                    expr(Let{"State", okOrReturn("Q"), std::move(use)})}));
    }

    // Ok(Item { name: P.try, size: Q.try }), in the wrapper that turns a
    // failed `.try` into the function's `Error(e)`: each `.try` sits in a
    // let's value inside another let's value (kexhq/kex#1075).
    {
        std::vector<ExprPtr> fields;
        fields.push_back(ref("NameField"));
        fields.push_back(ref("SizeField"));
        auto item = expr(
            Let{"NameField", tryOf("P", "Name"),
                expr(
                    Let{"SizeField", tryOf("Q", "Size"), constructOf("Item", std::move(fields))})});
        std::vector<ExprPtr> ok;
        ok.push_back(ref("Built"));
        TryCatch wrapper;
        wrapper.tryOnly = true;
        wrapper.body = expr(Let{"Built", std::move(item), constructOf("Ok", std::move(ok))});
        MatchClause rethrown;
        rethrown.patterns.push_back(bindVar("Failure"));
        std::vector<ExprPtr> error;
        error.push_back(ref("Failure"));
        rethrown.body = constructOf("Error", std::move(error));
        wrapper.clauses.push_back(std::move(rethrown));
        failures += check("tryInConstructor", {"P", "Q"}, expr(std::move(wrapper)));
    }

    if (failures == 0) {
        std::cout << "tail_returns_test: ok\n";
    }
    return failures == 0 ? 0 : 1;
}
