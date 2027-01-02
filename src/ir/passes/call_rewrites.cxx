#include "call_rewrites.hxx"
#include "../primitives.hxx"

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
    i.operands = Operands::Integer;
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

// The call a list's lets end in: what an append is handed as that list.
auto tailOf(ExprPtr& e) -> ExprPtr& {
    if (auto* let = std::get_if<Let>(&e->node)) {
        return tailOf(let->body);
    }
    return e;
}

// Appending B to R, where R ends in reversing a list, `[...a.reverse,
// ...b]`: the primitive that reverses A onto B in one pass instead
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
    onto.module = primitives::kListModule;
    onto.name = primitives::kReverseOnto;
    onto.arity = 2;
    onto.args.push_back(cloneExpr(*reversed->args[0]));
    onto.args.push_back(cloneExpr(*call.args[1]));
    onto.faultSite = reversed->faultSite;
    last = exprOf(std::move(onto));
    return front;
}

auto primitive(const std::string& name, ExprPtr left, ExprPtr right) -> ExprPtr {
    Call call;
    call.module = primitives::kModule;
    call.name = name;
    call.arity = 2;
    call.args.push_back(std::move(left));
    call.args.push_back(std::move(right));
    return exprOf(std::move(call));
}

auto intLit(const mpz_class& value) -> ExprPtr {
    return lit(LitKind::Int, value.get_str());
}

// 2^position: the number with that bit set.
auto maskOf(unsigned long position) -> mpz_class {
    return mpz_class(1) << position;
}

// `Bits.shiftLeft` and `Bits.shiftRight` at a literal distance: Erlang's own
// shift. The runtime's function only adds the check that the distance is not
// negative, and keeps it for any other distance (kexhq/kex#1440).
auto shiftBy(const Call& call, const std::string& shift) -> ExprPtr {
    return literalBitPosition(call.args[1])
               ? primitive(shift, cloneExpr(*call.args[0]), cloneExpr(*call.args[1]))
               : nullptr;
}
auto shiftLeft(const Call& call, CallRewriteContext&) -> ExprPtr {
    return shiftBy(call, primitives::kShiftLeft);
}
auto shiftRight(const Call& call, CallRewriteContext&) -> ExprPtr {
    return shiftBy(call, primitives::kShiftRight);
}

// `Bits.set`, `clear` and `toggle` at a literal index: one operation with the
// bit's mask.
auto setBit(const Call& call, CallRewriteContext&) -> ExprPtr {
    const auto position = literalBitPosition(call.args[1]);
    return position
               ? primitive(primitives::kBitOr, cloneExpr(*call.args[0]), intLit(maskOf(*position)))
               : nullptr;
}
auto clearBit(const Call& call, CallRewriteContext&) -> ExprPtr {
    const auto position = literalBitPosition(call.args[1]);
    return position
               ? primitive(
                     primitives::kBitAnd, cloneExpr(*call.args[0]), intLit(-maskOf(*position) - 1))
               : nullptr;
}
auto toggleBit(const Call& call, CallRewriteContext&) -> ExprPtr {
    const auto position = literalBitPosition(call.args[1]);
    return position
               ? primitive(primitives::kBitXor, cloneExpr(*call.args[0]), intLit(maskOf(*position)))
               : nullptr;
}

// `Bits.test?` at a literal index: whether the number has the bit's mask.
auto testBit(const Call& call, CallRewriteContext& context) -> ExprPtr {
    const auto position = literalBitPosition(call.args[1]);
    if (!position) {
        return nullptr;
    }
    const auto bit = context.fresh("_Bit");
    return exprOf(
        Let{bit,
            primitive(primitives::kBitAnd, cloneExpr(*call.args[0]), intLit(maskOf(*position))),
            intrinsic(Op::Neq, var(bit), intLit(0))});
}

using Key = std::tuple<std::string, std::string, std::size_t>;

auto registry() -> const std::map<Key, CallRewrite>& {
    static const std::map<Key, CallRewrite> rewrites = {
        {{"kex_intrinsic_integer", "modulo", 2}, flooredModulo},
        {{primitives::kListModule, primitives::kAppend, 2}, reverseOnto},
        {{"kex_intrinsic_bits", "shiftLeft", 2}, shiftLeft},
        {{"kex_intrinsic_bits", "shiftRight", 2}, shiftRight},
        {{"kex_intrinsic_bits", "set", 2}, setBit},
        {{"kex_intrinsic_bits", "clear", 2}, clearBit},
        {{"kex_intrinsic_bits", "toggle", 2}, toggleBit},
        {{"kex_intrinsic_bits", "test?", 2}, testBit},
    };
    return rewrites;
}

} // namespace

auto literalBitPosition(const ExprPtr& e) -> std::optional<unsigned long> {
    constexpr unsigned long kLargest = 1024;
    const auto* l = e ? std::get_if<Lit>(&e->node) : nullptr;
    mpz_class value;
    if (!l || l->kind != LitKind::Int || l->text.empty() || value.set_str(l->text, 10) != 0 ||
        value < 0 || value > kLargest) {
        return std::nullopt;
    }
    return value.get_ui();
}

auto findCallRewrite(const std::string& module, const std::string& name, std::size_t arity)
    -> CallRewrite {
    const auto found = registry().find({module, name, arity});
    return found == registry().end() ? nullptr : found->second;
}

} // namespace kex::ir
