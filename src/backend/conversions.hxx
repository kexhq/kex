#pragma once
// Where a value of a program goes between the form a backend keeps a type in
// and the one it keeps Any in, written out: ir::Convert.
//
// Lowering and the passes put types on names (ir::Proven, FunClause::result,
// FieldGet::type) and leave it at that, since BEAM keeps every value alike.
// This is the last thing done to a program for the other backends, whose
// emitters may then take each value to be what its place says, and convert
// where a Convert stands and nowhere else:
//
//  - A function's parameters and result are what all its clauses say alike.
//  - What a function value takes and answers, an intrinsic's arguments and
//    result, and the parts of a record, a variant, a tuple or a list are Any.
//  - An operation on operands known to be Integers or Floats takes and answers
//    those. A comparison takes two of one type, or two Any.
//    Its operands say which (ir::Intrinsic::operands), as those of arithmetic do.
//  - What a loop starts with and goes on with is what both are alike.
//  - A name bound by a pattern inside a value, or as a block's parameter, is
//    Any there and bound again as what it is known to be, for a body that
//    reads it. A guard comes before that, and reads the first.
#include "../ir/ir.hxx"

#include <cstddef>
#include <vector>

namespace kex::backend {

// Puts them in, and answers how many changes that took: none in a program that
// has them, whose every value is what its place takes.
auto convertTypes(std::vector<ir::FunDef>& functions) -> std::size_t;

} // namespace kex::backend
