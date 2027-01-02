#pragma once
// Which intrinsics a function reaches (Analyzer::computeReachedIntrinsics), and
// under which backend.
#include "../ast/ast.hxx"

namespace kex::semantic {

// Whether `match` asks for the backend (`match Kex.Intrinsic.Kex.backend() do`)
// and names none but the interpreter: every compiled backend takes the same arm.
auto tellsInterpretedFromCompiled(const ast::MatchExpr& match) -> bool;

} // namespace kex::semantic
