#pragma once

#include "ast.hxx"

namespace kex::ast {

// `f(x, a)` and `x.f(a)` are one call (kexhq/kex#1588). The checker turns the first into the second
// where `f` is called on a value, so that what it decides and what the backends run is one form.

// Turns `call`, a FunctionCall with a first argument, into the call on that argument.
auto callOnFirstArgument(Expr& call) -> void;

// Turns `call`, a DotCall, into the call of the plain function of its name, its receiver the first
// argument.
auto callPlainFunction(Expr& call) -> void;

// Turns every call of `program` changed so back to how it was written. Which calls are is for each
// check to decide: one that knows fewer functions than the next (a module checked before those it
// uses are loaded) decides differently.
auto restoreWrittenCalls(const Program& program) -> void;

} // namespace kex::ast
