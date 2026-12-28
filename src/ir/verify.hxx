#pragma once

#include "ir.hxx"

#include <optional>
#include <string>
#include <vector>

// What a lowered module must hold before it is emitted (kexhq/kex#709). A
// broken one is a bug in lowering or in a pass after it, said here by name
// rather than by `erlc` refusing the Core Erlang, or by the module failing
// when it runs:
//
// - every clause takes as many parameters as its function's arity;
// - no variable is read that nothing bound (`This` in a clause matching its
//   receiver by shape, kexhq/kex#803);
// - a call passes as many arguments as its arity says, and a local one names
//   a function the module defines at that arity;
// - no two functions share a name and an arity;
// - an operation has as many operands as it takes (operationProblem);
// - types agree (typeProblem): a value that shows what it is, a literal or what
//   an operation returns, is not named, returned or passed as something else.
namespace kex::ir {

// The problems, one line each, naming the function; none when it holds.
auto verify(const Module& module) -> std::vector<std::string>;

// What is wrong with `e` itself, if it is an operation with the wrong number of
// operands, or an operator written as a call of Erlang's function
// (erlang_operations.hxx), which the passes and the other backends would not
// know for what it is.
auto operationProblem(const Expr& e) -> std::optional<std::string>;

// What is wrong with the types (ir::Type) at `e` itself, or those of `clause`.
auto typeProblem(const Expr& e) -> std::optional<std::string>;
auto typeProblem(const FunClause& clause) -> std::optional<std::string>;

} // namespace kex::ir
