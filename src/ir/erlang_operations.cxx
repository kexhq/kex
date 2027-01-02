#include "erlang_operations.hxx"

#include "../common/well_known.hxx"
#include "primitives.hxx"
#include "runtime_modules.hxx"

#include <charconv>
#include <map>
#include <tuple>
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

struct Primitive {
    std::string module;
    std::string name;
    std::size_t arity;
    ErlangFunction erlang;
};

// The primitives, each with the Erlang function the BEAM runs for it.
auto primitiveTable() -> const std::vector<Primitive>& {
    namespace p = primitives;
    const auto& erlang = names::kErlangBifModule;
    const auto& maps = names::kErlangMapsModule;
    const auto& lists = names::kErlangListsModule;
    static const std::vector<Primitive> table = {
        {p::kModule, p::kFail, 1, {erlang, "error"}},
        {p::kModule, p::kJoined, 1, {erlang, "iolist_to_binary"}},
        {p::kModule, p::kIntegerText, 1, {erlang, "integer_to_binary"}},
        {p::kModule, p::kElements, 1, {erlang, "tuple_to_list"}},
        {p::kModule, p::kFunctionNamed, 3, {erlang, "make_fun"}},
        {p::kModule, p::kSelf, 0, {erlang, "self"}},
        {p::kModule, p::kSpawn, 1, {erlang, "spawn"}},
        {p::kModule, p::kKept, 1, {erlang, "get"}},
        {p::kModule, p::kBitAnd, 2, {erlang, "band"}},
        {p::kModule, p::kBitOr, 2, {erlang, "bor"}},
        {p::kModule, p::kBitXor, 2, {erlang, "bxor"}},
        {p::kModule, p::kBitNot, 1, {erlang, "bnot"}},
        {p::kModule, p::kShiftLeft, 2, {erlang, "bsl"}},
        {p::kModule, p::kShiftRight, 2, {erlang, "bsr"}},
        {p::kMapModule, p::kGet, 2, {maps, "get"}},
        {p::kMapModule, p::kGetOr, 3, {maps, "get"}},
        {p::kMapModule, p::kFind, 2, {maps, "find"}},
        {p::kMapModule, p::kHas, 2, {maps, "is_key"}},
        {p::kMapModule, p::kPut, 3, {maps, "put"}},
        {p::kMapModule, p::kRemove, 2, {maps, "remove"}},
        {p::kMapModule, p::kMerge, 2, {maps, "merge"}},
        {p::kMapModule, p::kSize, 1, {maps, "size"}},
        {p::kMapModule, p::kKeys, 1, {maps, "keys"}},
        {p::kMapModule, p::kValues, 1, {maps, "values"}},
        {p::kMapModule, p::kFrom, 1, {maps, "from_list"}},
        {p::kListModule, p::kAppend, 2, {lists, "append"}},
        {p::kListModule, p::kReverseOnto, 2, {lists, "reverse"}},
        {p::kListModule, p::kAll, 2, {lists, "all"}},
    };
    return table;
}

using Key = std::tuple<std::string, std::string, std::size_t>;

auto primitiveOf(const std::string& module, const std::string& name, std::size_t arity)
    -> const Primitive* {
    static const auto byErlang = [] {
        std::map<Key, const Primitive*> out;
        for (const auto& each : primitiveTable()) {
            out.emplace(Key{each.erlang.module, each.erlang.name, each.arity}, &each);
        }
        return out;
    }();
    const auto found = byErlang.find({module, name, arity});
    return found == byErlang.end() ? nullptr : found->second;
}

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

auto erlangFunction(const Call& call) -> ErlangFunction {
    static const auto byName = [] {
        std::map<Key, const ErlangFunction*> out;
        for (const auto& each : primitiveTable()) {
            out.emplace(Key{each.module, each.name, each.arity}, &each.erlang);
        }
        return out;
    }();
    const auto found = byName.find({call.module, call.name, call.args.size()});
    return found == byName.end() ? ErlangFunction{runtime::erlangModule(call.module), call.name}
                                 : *found->second;
}

auto isNeutral(const std::string& module, const std::string& name, const std::vector<ExprPtr>& args)
    -> bool {
    return (module == names::kErlangBifModule &&
            (erlangOperation(name, args.size()) || elementPosition(name, args))) ||
           primitiveOf(module, name, args.size());
}

auto erlangCall(const std::string& module, const std::string& name, std::vector<ExprPtr> args)
    -> ExprPtr {
    const auto arity = static_cast<int>(args.size());
    auto out = std::make_unique<Expr>();
    if (module == names::kErlangBifModule) {
        if (const auto position = elementPosition(name, args)) {
            return fieldGet(std::move(args[1]), *position);
        }
        if (const auto op = erlangOperation(name, args.size())) {
            out->node = erlangIntrinsic(*op, std::move(args));
            return out;
        }
    }
    const auto* primitive = primitiveOf(module, name, args.size());
    out->node = Call{
        primitive ? primitive->module : runtime::fromErlangModule(module),
        primitive ? primitive->name : name, arity, std::move(args)};
    return out;
}

} // namespace kex::ir
