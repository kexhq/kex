#pragma once
// The IR's operations as Erlang spells them: `erlang:'=:='` is Op::Eq. Only
// what reads or writes Erlang needs this: the emitter, the import of the
// runtime's functions, and a program's own `BEAM.erlang` calls.
#include "ir.hxx"

#include <optional>
#include <string_view>

namespace kex::ir {

// The function of the module `erlang` an op is, for the ops that are one; null
// for the rest.
auto erlangOperator(Op op) -> const char*;

// The op `erlang:name/arity` is, if it is one: `div` is Op::Quot, `/` Op::Div.
auto erlangOperation(std::string_view name, std::size_t arity) -> std::optional<Op>;

// `erlang:name(args)` as that op: raw, where it is arithmetic.
auto erlangIntrinsic(Op op, std::vector<ExprPtr> args) -> Intrinsic;

// The Erlang function a call of a module or of the runtime is: for a primitive
// (primitives.hxx) the one the BEAM has for it, else the one it names.
struct ErlangFunction {
    std::string module;
    std::string name;
};
auto erlangFunction(const Call& call) -> ErlangFunction;

// Whether the IR has its own way to say `module:name(args)`: an op, a read of a
// field (FieldGet) for `erlang:element` at a position written out, or a
// primitive.
auto isNeutral(const std::string& module, const std::string& name, const std::vector<ExprPtr>& args)
    -> bool;

// `module:name(args)`, said that way where there is one, else as the call.
auto erlangCall(const std::string& module, const std::string& name, std::vector<ExprPtr> args)
    -> ExprPtr;

} // namespace kex::ir
