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
//   beside `kex_prelude.beam`. Or it is one of the program's other modules:
//   its unit's (`setUnitModules`), or a unit's below, which records those
//   it may copy (`copyableFunctions`) in its interface.
// - What is copied may also read and write what Erlang keeps outside the
//   process (`BEAM.atomics.get`): that fails with an atom, never a message
//   of Kex's that needs a place.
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

// Every function of `mod`, as lowered: what a backend that takes the whole
// program compiles the standard library from.
auto everyFunction(const Module& mod) -> std::vector<FunDef>;

// Of a simplified module, the small functions that cannot fail whatever they
// are passed, but where they touch Erlang's state, constants of a literal
// value among them: what a unit of the program lets the units above it inline.
// None builds a record or a variant, which its module must be loaded to show.
// They are part of its interface, so they hold no place in a source file: an
// edit that only moves code changes none of them.
auto copyableFunctions(const Module& mod) -> std::vector<FunDef>;

// The modules of the unit being built, whose functions its modules may inline
// from each other. They are read where they are: cleared before a pass that
// adds functions to a module.
auto setUnitModules(const std::vector<Module>& modules) -> void;
auto clearUnitModules() -> void;
// The functions (`copyableFunctions`) of the units the one being built
// reaches, by module.
auto setProgramFunctions(ForeignFunctions load) -> void;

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
