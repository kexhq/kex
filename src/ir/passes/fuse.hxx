#pragma once
// List fusion (IR → IR).
//
// `xs.map { |x| x * 2 }.filter { |x| x > 3 }.reduce(0) { |a, x| a + x }` built
// two lists only to take them apart again: after specialize-blocks each stage
// is a copy that walks a list, and each but the last builds the next. Where
// one copy's result is only the list another walks, this pass makes one
// function of the two that walks the first list once, handing each element
// the first would have put in its list straight to the second.
//
// Only copies whose blocks are pure (FunDef::pureCopy): fused, the second
// stage's block runs between the first stage's, element by element, where it
// ran after all of them, and with nothing to observe the difference only the
// time it takes changes.
//
// What a copy is, it says by its shape, not by its name. It walks its first
// parameter, a list: `[]` in one clause, `[head | rest]` in another, and
// `rest` read only as the first argument of its own recursion.
// - A producer answers `[]` for the empty list and, for the rest, either
//   `[e | t]` with `t` its own recursion, or its recursion alone: one or no
//   element per element it walks (`map`, `filter`).
// - Any copy so shaped consumes, when its recursion is in tail position or
//   is a producer's (`reduce`, `each`, another `map`).
#include "../ir.hxx"

namespace kex::ir {

auto fuseLists(Module& mod) -> void;

// `data.bytes.reduce(0) { |sum, byte| sum + byte }` built a list of a Binary's
// bytes only to walk it. Where a walk is all that reads that list, this pass
// makes a copy of the walk that matches the Binary's storage instead, byte by
// byte, and calls that with the Binary. It runs after fuseLists, so a chain
// over the bytes is one walk by then. For BEAM alone: the other backends have
// no such pattern.
//
// The walk's blocks need not be pure: taking the bytes has no effect, so
// nothing they do is done in another order.
//
// A walk that only works out the integer the bytes write, from 0 as
// `number * 256 + byte`, is one call of the runtime.
//
// A `take` of what only it reads of a `drop`, which is `Binary.slice`, makes
// one Binary here instead of two.
auto fuseBytes(Module& mod) -> void;

} // namespace kex::ir
