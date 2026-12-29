#include "erlang_operations.hxx"

#include "../common/well_known.hxx"

#include <charconv>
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
        case Op::IsInteger: return "is_integer";
        case Op::IsFloat: return "is_float";
        case Op::IsNumber: return "is_number";
        case Op::IsString: return "is_binary";
        case Op::IsBool: return "is_boolean";
        case Op::IsAtom: return "is_atom";
        case Op::IsList: return "is_list";
        case Op::IsMap: return "is_map";
        case Op::IsTuple: return "is_tuple";
        case Op::IsProcess: return "is_pid";
        case Op::IsReference: return "is_reference";
        case Op::IsFunction:
        case Op::TakesArguments: return "is_function";
        case Op::IsTagged: return "is_record";
        case Op::TupleSize: return "tuple_size";
        case Op::And:
        case Op::Or:
        case Op::Pow:
        case Op::Join: return nullptr;
    }
    return nullptr;
}

auto erlangOperation(std::string_view name, std::size_t arity) -> std::optional<Op> {
    for (const auto op :
         {Op::Add,
          Op::Sub,
          Op::Mul,
          Op::Div,
          Op::Quot,
          Op::Mod,
          Op::Neg,
          Op::Eq,
          Op::Neq,
          Op::SameNumber,
          Op::OtherNumber,
          Op::Lt,
          Op::Gt,
          Op::Lte,
          Op::Gte,
          Op::Both,
          Op::Either,
          Op::Not,
          Op::IsInteger,
          Op::IsFloat,
          Op::IsNumber,
          Op::IsString,
          Op::IsBool,
          Op::IsAtom,
          Op::IsList,
          Op::IsMap,
          Op::IsTuple,
          Op::IsProcess,
          Op::IsReference,
          Op::IsFunction,
          Op::TakesArguments,
          Op::IsTagged,
          Op::TupleSize}) {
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

namespace {

// The position `erlang:element` reads, where that is written out.
auto elementPosition(std::string_view name, const std::vector<ExprPtr>& args)
    -> std::optional<int> {
    const auto* at =
        name == "element" && args.size() == 2 ? std::get_if<Lit>(&args[0]->node) : nullptr;
    if (!at || at->kind != LitKind::Int) {
        return std::nullopt;
    }
    int position = 0;
    const auto* last = at->text.data() + at->text.size();
    const auto [end, error] = std::from_chars(at->text.data(), last, position);
    return error == std::errc{} && end == last && position > 0 ? std::optional(position)
                                                               : std::nullopt;
}

} // namespace

auto isNeutral(std::string_view name, const std::vector<ExprPtr>& args) -> bool {
    return erlangOperation(name, args.size()) || elementPosition(name, args);
}

auto erlangCall(const std::string& name, std::vector<ExprPtr> args) -> ExprPtr {
    if (const auto position = elementPosition(name, args)) {
        return fieldGet(std::move(args[1]), *position);
    }
    auto out = std::make_unique<Expr>();
    if (const auto op = erlangOperation(name, args.size())) {
        out->node = erlangIntrinsic(*op, std::move(args));
    } else {
        const auto arity = static_cast<int>(args.size());
        out->node = Call{names::kErlangBifModule, name, arity, std::move(args)};
    }
    return out;
}

} // namespace kex::ir
