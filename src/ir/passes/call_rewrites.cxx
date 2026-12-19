#include "call_rewrites.hxx"

#include "../clone.hxx"

#include <gmpxx.h>

#include <map>
#include <tuple>
#include <utility>

namespace kex::ir {

namespace {

auto exprOf(auto node) -> ExprPtr {
    auto e = std::make_unique<Expr>();
    e->node = std::move(node);
    return e;
}

auto intrinsic(Op op, ExprPtr left, ExprPtr right) -> ExprPtr {
    Intrinsic i{};
    i.op = op;
    i.args.push_back(std::move(left));
    i.args.push_back(std::move(right));
    return exprOf(std::move(i));
}

auto isNonzeroIntLit(const ExprPtr& e) -> bool {
    const auto* l = e ? std::get_if<Lit>(&e->node) : nullptr;
    if (!l || l->kind != LitKind::Int || l->text.empty()) {
        return false;
    }
    mpz_class value;
    return value.set_str(l->text, 10) == 0 && value != 0;
}

// ---- The lowerings ----------------------------------------------------------

// `kex_intrinsic_integer:modulo(A, K)`, the floored modulo behind `modulo`,
// `even?` and `odd?`, with K an integer literal other than zero: the
// runtime's own ((A rem K) + K) rem K. Only a zero divisor makes it fail on
// the Integer a checked program passes, so the result cannot fail, and the
// callers inline where they are called (kexhq/kex#1274).
auto flooredModulo(const Call& call, CallRewriteContext& context) -> ExprPtr {
    if (!isNonzeroIntLit(call.args[1])) {
        return nullptr;
    }
    const auto remainder = context.fresh("_Rem");
    const auto shifted = context.fresh("_Shifted");
    const auto divisor = [&] { return cloneExpr(*call.args[1]); };
    return exprOf(
        Let{remainder, intrinsic(Op::Mod, cloneExpr(*call.args[0]), divisor()),
            exprOf(
                Let{shifted, intrinsic(Op::Add, var(remainder), divisor()),
                    intrinsic(Op::Mod, var(shifted), divisor())})});
}

// The call a list's lets end in: what `lists:append` is handed as that list.
auto tailOf(ExprPtr& e) -> ExprPtr& {
    if (auto* let = std::get_if<Let>(&e->node)) {
        return tailOf(let->body);
    }
    return e;
}

// `lists:append(R, B)` where R ends in reversing a list, `[...a.reverse,
// ...b]`: `lists:reverse(A, B)`, which reverses A onto B in one pass instead
// of reversing it and copying the result again (kexhq/kex#1276). B's lets now
// run before the reverse, which cannot fail on a list and has no effect.
auto reverseOnto(const Call& call, CallRewriteContext&) -> ExprPtr {
    if (!call.args[0] || !call.args[1]) {
        return nullptr;
    }
    auto front = cloneExpr(*call.args[0]);
    auto& last = tailOf(front);
    const auto* reversed = std::get_if<Call>(&last->node);
    if (!reversed || reversed->args.size() != 1 || reversed->name != "reverse" ||
        (reversed->module != "kex_intrinsic_list" && reversed->module != "lists")) {
        return nullptr;
    }
    Call onto;
    onto.module = "lists";
    onto.name = "reverse";
    onto.arity = 2;
    onto.args.push_back(cloneExpr(*reversed->args[0]));
    onto.args.push_back(cloneExpr(*call.args[1]));
    onto.faultSite = reversed->faultSite;
    last = exprOf(std::move(onto));
    return front;
}

using Key = std::tuple<std::string, std::string, std::size_t>;

auto registry() -> const std::map<Key, CallRewrite>& {
    static const std::map<Key, CallRewrite> rewrites = {
        {{"kex_intrinsic_integer", "modulo", 2}, flooredModulo},
        {{"lists", "append", 2}, reverseOnto},
    };
    return rewrites;
}

} // namespace

auto findCallRewrite(const std::string& module, const std::string& name, std::size_t arity)
    -> CallRewrite {
    const auto found = registry().find({module, name, arity});
    return found == registry().end() ? nullptr : found->second;
}

} // namespace kex::ir
