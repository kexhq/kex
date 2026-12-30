#pragma once
// The `clause-tests` IR pass: a function a clause of which asks what no BEAM
// guard can (`FunClause::test`, a parameter compared with a constant; or a
// guard that calls the runtime, the test for an open record type) becomes
// one clause that takes anything, and a match in its body between the written
// ones. It runs first: no later pass meets a `test`.
#include "../ir.hxx"

namespace kex::ir {

auto expandClauseTests(Module& module) -> void;

} // namespace kex::ir
