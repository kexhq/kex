#include "bool_conditions.hxx"

#include "../walk.hxx"

#include <string>
#include <unordered_set>
#include <utility>

namespace kex::ir {

namespace {

auto isAtom(const ExprPtr& e, const char* atom) -> bool {
    const auto* l = e ? std::get_if<Lit>(&e->node) : nullptr;
    return l && l->kind == LitKind::Atom && l->text == atom;
}

auto isVar(const ExprPtr& e, const std::string& name) -> bool {
    const auto* v = e ? std::get_if<Var>(&e->node) : nullptr;
    return v && v->name == name;
}

auto erlangCall(const ExprPtr& e, const char* name) -> const Call* {
    const auto* c = e ? std::get_if<Call>(&e->node) : nullptr;
    return c && c->module == "erlang" && c->name == name && c->args.size() == 2 ? c : nullptr;
}

// `erlang:'=/='(Var, 'atom')`.
auto differsFrom(const ExprPtr& e, const std::string& name, const char* atom) -> bool {
    const auto* c = erlangCall(e, "=/=");
    return c && isVar(c->args[0], name) && isAtom(c->args[1], atom);
}

// Whether `let` is the truthiness test Lowering::truthyTest builds:
//   let <V> = Cond in and(and(V =/= 'false', V =/= 'None'), V =/= 'Kex.Unit')
auto isTruthinessTest(const Let& let) -> bool {
    const auto* outer = erlangCall(let.body, "and");
    if (!outer || !differsFrom(outer->args[1], let.name, "Kex.Unit")) {
        return false;
    }
    const auto* inner = erlangCall(outer->args[0], "and");
    return inner && differsFrom(inner->args[0], let.name, "false") &&
           differsFrom(inner->args[1], let.name, "None");
}

// Rewrites bottom-up, so a test inside a condition is gone before the
// condition is judged.
auto rewrite(ExprPtr& e) -> void {
    if (!e) {
        return;
    }
    forEachChild(*e, [](ExprPtr& child) { rewrite(child); });
    auto* let = std::get_if<Let>(&e->node);
    if (let && let->value && isTruthinessTest(*let) && provenBoolean(*let->value)) {
        ExprPtr condition = std::move(let->value);
        e = std::move(condition);
    }
}

} // namespace

auto provenBoolean(const Expr& e) -> bool {
    if (const auto* l = std::get_if<Lit>(&e.node)) {
        return l->kind == LitKind::Bool ||
               (l->kind == LitKind::Atom && (l->text == "true" || l->text == "false"));
    }
    // Comparisons and boolean connectives lower to an Intrinsic, not a Call:
    // `1 > 2` is `Intrinsic{Op::Gt}`, and only emit_core turns it into
    // `call 'erlang':'>'`.
    if (const auto* i = std::get_if<Intrinsic>(&e.node)) {
        switch (i->op) {
            case Op::Eq:
            case Op::Neq:
            case Op::Lt:
            case Op::Gt:
            case Op::Lte:
            case Op::Gte:
            case Op::And:
            case Op::Or:
            case Op::Not: return true;
            default: return false;
        }
    }
    if (const auto* c = std::get_if<Call>(&e.node)) {
        if (c->module != "erlang") {
            return false;
        }
        static const std::unordered_set<std::string> boolBifs = {
            "==",        "/=",          "=:=",          "=/=",       "<",
            ">",         "=<",          ">=",           "not",       "and",
            "or",        "xor",         "is_atom",      "is_binary", "is_boolean",
            "is_float",  "is_function", "is_integer",   "is_list",   "is_map",
            "is_number", "is_pid",      "is_reference", "is_tuple",
        };
        return boolBifs.count(c->name) > 0;
    }
    if (const auto* let = std::get_if<Let>(&e.node)) {
        return let->body && provenBoolean(*let->body);
    }
    if (const auto* seq = std::get_if<Seq>(&e.node)) {
        return !seq->exprs.empty() && seq->exprs.back() && provenBoolean(*seq->exprs.back());
    }
    if (const auto* match = std::get_if<Match>(&e.node)) {
        if (match->clauses.empty()) {
            return false;
        }
        for (const auto& clause : match->clauses) {
            if (!clause.body || !provenBoolean(*clause.body)) {
                return false;
            }
        }
        return true;
    }
    return false;
}

auto boolConditions(Module& module) -> void {
    for (auto& function : module.functions) {
        for (auto& clause : function.clauses) {
            if (clause.guard) {
                rewrite(*clause.guard);
            }
            rewrite(clause.body);
        }
    }
}

} // namespace kex::ir
