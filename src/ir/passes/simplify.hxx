#pragma once
// Simplification and inlining (IR → IR).
//
// What the compiler can work out of a function body, it works out here, so
// the BEAM never computes it: `api.within(30.second)` is the record holding
// `30000`, `isZero(3)` is `false`.
//
// - A call is replaced by the callee's body when that body, with the call's
//   arguments in place and simplified, leaves nothing that can fail or has
//   an effect: no call but a type test or a comparison, no arithmetic that
//   can overflow or divide by zero, no `match` that can find no clause. A
//   failure inside the callee would name the call's place
//   (Call::faultSite); code that cannot fail needs no place. The callee is a
//   function of this module, or one of the standard library's: its build
//   records the small functions a caller may inline (`inlinableFunctions`)
//   beside `kex_prelude.beam`.
// - Arithmetic and comparisons on literals are computed (integers exactly).
// - A `let` of a literal or a variable is substituted into its body; a
//   `let` nothing reads, of a value that cannot fail, is dropped.
// - A field read of a record built in the same function is the field's
//   value; a type test of a value of known shape is its answer.
// - A `match` on a value of known shape keeps only the clause it takes, and
//   loses the clauses it cannot take.
#include "../ir.hxx"
#include "specialize.hxx"

#include <functional>
#include <set>
#include <vector>

namespace kex::ir {

auto simplifyModule(Module& mod) -> void;

// The functions of `mod` another module may inline: small, and with nothing
// in them that belongs to the function they are written in (an early
// `return`, a `.try`, a `receive`). Taken as lowered, before any module pass.
auto inlinableFunctions(const Module& mod) -> std::vector<FunDef>;

// Where those functions come from, by the module that defines them: read the
// first time a call might use one.
auto setInlinableFunctions(ForeignFunctions load) -> void;
// The modules the program being built compiles itself, nested ones included
// (`Kex.Rational` for a `using Rational`). Its copy of a standard library
// module names its functions as its own build does (`ceil`, where the
// runtime's has `ceil/Rational.Rational`), so no function is copied out of
// one, nor one calling into one. None by default.
auto setProgramModules(std::set<std::string> roots) -> void;

} // namespace kex::ir
