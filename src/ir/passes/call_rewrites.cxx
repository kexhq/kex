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

using Key = std::tuple<std::string, std::string, std::size_t>;

auto registry() -> const std::map<Key, CallRewrite>& {
    static const std::map<Key, CallRewrite> rewrites = {
        {{"kex_intrinsic_integer", "modulo", 2}, flooredModulo},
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
