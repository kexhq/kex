#pragma once
// A loop's tuple, carried as its elements (IR → IR).
//
// `xs.reduce((1, 0)) { |(a, b), x| (a + x, b + a) }` made a tuple for every
// element, which the next one only took apart. Where a function of this module
// takes a parameter apart as a tuple and hands itself a new one each time it
// recurses, this pass makes a copy that takes the elements instead, and a
// caller that has just made the tuple calls that. The tuple is made once, where
// the loop answers it.
//
// Only where every recursion makes its tuple in sight, or hands the same one on:
// any other use of the parameter keeps the function as it is.
#include "../ir.hxx"

namespace kex::ir {

auto unpackState(Module& mod) -> void;

} // namespace kex::ir
