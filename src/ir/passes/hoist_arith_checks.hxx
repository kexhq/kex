#pragma once
// The `hoist-arith-checks` IR pass. A Float op that may overflow is emitted
// in a try, so BEAM's bare `badarith` fails with the walker's message (the
// op, its place, the sign of the infinity). In a loop that try is set up on
// every turn: a quarter of spectral-norm's time on Linux.
//
// A function of the module's own (not exported) that only computes gives the
// same answer every time it runs: every call it makes goes to another such
// function or to an Erlang or runtime function that computes from its
// arguments alone, and it calls no function value. This is decided on the
// IR as the passes left it, where a loop copy calls the block it was given
// (`entry(i, j)`) rather than a function value. Its ops are emitted bare
// (ArithChecks::Bare), and a twin computes them checked (ArithChecks::
// Checked). Every call from elsewhere runs in one try; a `badarith` out of it
// runs the twin with the same arguments, which fails at the same op with the
// walker's message.
// Running it again repeats no effect, as it has none.
//
// A function stays as it was when its ops would not be its own to answer
// for: a `rescue` in it or an early return, or a tail call into it from a
// function it may reach again, which the try would turn into a stack that
// grows on every turn.
#include "../ir.hxx"

namespace kex::ir {

auto hoistArithChecks(Module& module) -> void;

} // namespace kex::ir
