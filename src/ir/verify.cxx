#include "verify.hxx"

#include "../common/well_known.hxx"
#include "clone.hxx"
#include "erlang_operations.hxx"
#include "walk.hxx"

#include <algorithm>
#include <functional>
#include <set>
#include <utility>

namespace kex::ir {

namespace {

auto named(const FunDef& function) -> std::string {
    return function.name + "/" + std::to_string(function.arity);
}

using Local = std::pair<std::string, int>;

// +expr+ and every expression in it, with the local functions in
// scope there: a `LetRec` (a loop, a guard's continuation) is one in its own
// body and in what follows it.
auto forEachNested(
    const Expr& expr,
    std::set<Local>& locals,
    const std::function<void(const Expr&, const std::set<Local>&)>& visit) -> void {
    visit(expr, locals);
    if (const auto* letrec = std::get_if<LetRec>(&expr.node)) {
        const Local local{letrec->name, static_cast<int>(letrec->params.size())};
        const bool added = locals.insert(local).second;
        forEachChild(expr, [&](const ExprPtr& child) {
            if (child) {
                forEachNested(*child, locals, visit);
            }
        });
        if (added) {
            locals.erase(local);
        }
        return;
    }
    forEachChild(expr, [&](const ExprPtr& child) {
        if (child) {
            forEachNested(*child, locals, visit);
        }
    });
}

} // namespace

auto operationProblem(const Expr& e) -> std::optional<std::string> {
    if (const auto* call = std::get_if<Call>(&e.node)) {
        if (call->module == names::kErlangBifModule && isNeutral(call->name, call->args)) {
            return "calls erlang:" + call->name + ", which is an operation";
        }
        return std::nullopt;
    }
    const auto* in = std::get_if<Intrinsic>(&e.node);
    if (!in) {
        return std::nullopt;
    }
    if (const auto count = operandCount(in->op); count && *count != in->args.size()) {
        return "has an operation on " + std::to_string(in->args.size()) +
               " operand(s) instead of " + std::to_string(*count);
    }
    return std::nullopt;
}

namespace {

auto wellFormed(const Type& type) -> bool {
    const bool declared = type.kind == Type::Kind::Record || type.kind == Type::Kind::Variant;
    return declared != type.name.empty();
}

auto wellFormed(const Pattern& pattern) -> bool {
    return wellFormed(pattern.proven.type) && (!pattern.rest || wellFormed(*pattern.rest)) &&
           std::ranges::all_of(pattern.args, [](const auto& part) { return wellFormed(*part); });
}

// What `e` shows its value to be, whatever is around it.
auto shownType(const Expr& e) -> Type {
    using Kind = Type::Kind;
    if (const auto* literal = std::get_if<Lit>(&e.node)) {
        switch (literal->kind) {
            case LitKind::Int: return {Kind::Integer, {}};
            case LitKind::Float: return {Kind::Float, {}};
            case LitKind::String: return {Kind::String, {}};
            case LitKind::Bool: return {Kind::Bool, {}};
            default: return {};
        }
    }
    if (const auto* operation = std::get_if<Intrinsic>(&e.node)) {
        if (operation->op == Op::Join) {
            return {Kind::String, {}};
        }
        if (isComparison(operation->op) || isTypeTest(operation->op)) {
            return {Kind::Bool, {}};
        }
    }
    if (std::holds_alternative<MakeList>(e.node)) {
        return {Kind::List, {}};
    }
    if (const auto* let = std::get_if<Let>(&e.node); let && let->body) {
        return shownType(*let->body);
    }
    return {};
}

auto agree(const Type& a, const Type& b) -> bool {
    return !a.known() || !b.known() || a == b;
}

constexpr const char* kMalformed = "has a type without a name, or a name without its type";

} // namespace

auto typeProblem(const Expr& e) -> std::optional<std::string> {
    if (const auto* let = std::get_if<Let>(&e.node)) {
        if (!wellFormed(let->proven.type)) {
            return kMalformed;
        }
        if (let->value && !agree(shownType(*let->value), let->proven.type)) {
            return "binds `" + let->name + "` to a value of another type";
        }
    } else if (const auto* get = std::get_if<FieldGet>(&e.node)) {
        if (!wellFormed(get->type)) {
            return kMalformed;
        }
    } else if (const auto* match = std::get_if<Match>(&e.node)) {
        for (const auto& clause : match->clauses) {
            if (!std::ranges::all_of(
                    clause.patterns, [](const auto& p) { return !p || wellFormed(*p); })) {
                return kMalformed;
            }
        }
    } else if (const auto* convert = std::get_if<Convert>(&e.node)) {
        if (!wellFormed(convert->from) || !wellFormed(convert->to)) {
            return kMalformed;
        }
        if (convert->from.known() == convert->to.known()) {
            return "converts a value neither to Any nor from it";
        }
        if (convert->value && !agree(shownType(*convert->value), convert->from)) {
            return "converts a value from a type it is not of";
        }
    }
    return std::nullopt;
}

auto typeProblem(const FunClause& clause) -> std::optional<std::string> {
    if (!wellFormed(clause.result) ||
        !std::ranges::all_of(clause.params, [](const auto& p) { return !p || wellFormed(*p); })) {
        return kMalformed;
    }
    if (clause.body && !agree(shownType(*clause.body), clause.result)) {
        return "returns a value of another type than its result";
    }
    return std::nullopt;
}

auto verify(const Module& module) -> std::vector<std::string> {
    std::vector<std::string> problems;
    std::set<std::pair<std::string, int>> defined;
    for (const auto& function : module.functions) {
        if (!defined.emplace(function.name, function.arity).second) {
            problems.push_back(named(function) + " is defined twice");
        }
    }
    for (const auto& function : module.functions) {
        for (const auto& clause : function.clauses) {
            if (static_cast<int>(clause.params.size()) != function.arity) {
                problems.push_back(
                    named(function) + " has a clause of " + std::to_string(clause.params.size()) +
                    " parameter(s)");
            }
            if (const auto problem = typeProblem(clause)) {
                problems.push_back(named(function) + " " + *problem);
            }
            std::set<std::string> bound;
            for (const auto& param : clause.params) {
                if (param) {
                    bindPattern(*param, bound);
                }
            }
            std::set<std::string> unbound;
            if (clause.guard && *clause.guard) {
                collectFree(**clause.guard, bound, unbound);
            }
            if (clause.body) {
                collectFree(*clause.body, bound, unbound);
            }
            for (const auto& name : unbound) {
                problems.push_back(named(function) + " reads `" + name + "`, which nothing binds");
            }
            const auto check = [&](const Expr& each, const std::set<Local>& locals) {
                if (const auto problem = operationProblem(each)) {
                    problems.push_back(named(function) + " " + *problem);
                }
                if (const auto problem = typeProblem(each)) {
                    problems.push_back(named(function) + " " + *problem);
                }
                const auto* found = std::get_if<Call>(&each.node);
                if (!found) {
                    return;
                }
                const auto& call = *found;
                if (static_cast<int>(call.args.size()) != call.arity) {
                    problems.push_back(
                        named(function) + " calls " + call.name + "/" + std::to_string(call.arity) +
                        " with " + std::to_string(call.args.size()) + " argument(s)");
                }
                if (call.module.empty() && !defined.count({call.name, call.arity}) &&
                    !locals.count({call.name, call.arity})) {
                    problems.push_back(
                        named(function) + " calls " + call.name + "/" + std::to_string(call.arity) +
                        ", which this module does not define");
                }
            };
            std::set<Local> locals;
            if (clause.guard && *clause.guard) {
                forEachNested(**clause.guard, locals, check);
            }
            if (clause.body) {
                forEachNested(*clause.body, locals, check);
            }
        }
    }
    return problems;
}

} // namespace kex::ir
