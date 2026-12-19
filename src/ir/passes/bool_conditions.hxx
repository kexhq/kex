#pragma once
// The `bool-conditions` IR pass: a condition is lowered behind Kex's
// truthiness test (only `false`, `None` and `()` are falsy), three
// comparisons, because lowering sees only the condition's IR. Where the
// condition is proved a Bool by its IR, the test is the condition itself.
//
// Lowering already skips the test for a condition that is a comparison or a
// boolean BIF as it lowers it. This pass catches the rest once the passes
// before it have run: a `filter` or `find` condition is a block call until
// specialize-blocks puts the block's body in its place, and only then is it a
// comparison (kexhq/kex#1278).
#include "../ir.hxx"

namespace kex::ir {

// Whether `e`'s value can only be `true` or `false`: a Bool literal, a
// comparison or boolean connective, a boolean BIF, or a let, sequence or
// match every one of whose values is one. Missing a case costs three
// comparisons, not correctness.
auto provenBoolean(const Expr& e) -> bool;

auto boolConditions(Module& module) -> void;

} // namespace kex::ir
