#include "erlang_operations.hxx"

#include <utility>

namespace kex::ir {

auto erlangOperator(Op op) -> const char* {
    switch (op) {
        case Op::Add: return "+";
        case Op::Sub: return "-";
        case Op::Mul: return "*";
        case Op::Div: return "/";
        case Op::Quot: return "div";
        case Op::Mod: return "rem";
        case Op::Neg: return "-";
        case Op::Eq: return "=:=";
        case Op::Neq: return "=/=";
        case Op::SameNumber: return "==";
        case Op::OtherNumber: return "/=";
        case Op::Lt: return "<";
        case Op::Gt: return ">";
        case Op::Lte: return "=<";
        case Op::Gte: return ">=";
        case Op::Both: return "and";
        case Op::Either: return "or";
        case Op::Not: return "not";
        case Op::And:
        case Op::Or:
        case Op::Pow:
        case Op::Join: return nullptr;
    }
    return nullptr;
}

auto erlangOperation(std::string_view name, std::size_t arity) -> std::optional<Op> {
    for (const auto op :
         {Op::Add, Op::Sub, Op::Mul, Op::Div, Op::Quot, Op::Mod, Op::Neg, Op::Eq, Op::Neq,
          Op::SameNumber, Op::OtherNumber, Op::Lt, Op::Gt, Op::Lte, Op::Gte, Op::Both, Op::Either,
          Op::Not}) {
        if (name == erlangOperator(op) && operandCount(op) == arity) {
            return op;
        }
    }
    return std::nullopt;
}

auto erlangIntrinsic(Op op, std::vector<ExprPtr> args) -> Intrinsic {
    Intrinsic out{op, std::move(args)};
    out.raw = isArithmetic(op);
    return out;
}

} // namespace kex::ir
