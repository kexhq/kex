#pragma once
// The `tail-returns` IR pass: an early `return` whose value is the function's
// value anyway, in tail position or in a match whose other clauses fall
// through to the rest of the body, becomes that value. The emitter then needs
// no throw for it, and no try/catch around the body, so a recursive call
// after it stays a tail call (kexhq/kex#1084). A failed `.try` is such a
// return: the throw a wrapper around the body turned into `Error(e)` or
// `None` becomes `return Error(e)` or `return None` first, and the wrapper
// goes (kexhq/kex#1075).
#include "../ir.hxx"

namespace kex::ir {

auto tailReturns(Module& module) -> void;

} // namespace kex::ir
