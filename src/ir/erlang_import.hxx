#pragma once
// The runtime's Erlang functions as lowering IR, so the `simplify` pass can
// inline them as it inlines the standard library's Kex functions: a
// `kex_intrinsic_list:first(xs)` the prelude forwards to becomes the `case`
// it is, and `kex_intrinsic_number:abs(n)` the `erlang:abs(n)` it calls.
//
// Read from the abstract code the runtime build keeps in each intrinsic
// module's `Dbgi` chunk (uncompressed: CMakeLists.txt). Only what translates
// exactly is taken: exported functions whose clauses have no guards, and
// whose bodies are made of variables, literals, tuples, lists, calls of
// exported functions and `case`. Anything else (a guard, `try`, `receive`, a
// fun, a map, a short-circuit operator) leaves the function out; the pass
// decides at each call, as for any callee, whether the copy is worth it.
#include "../beam/beam_file.hxx"
#include "ir.hxx"

#include <string>
#include <vector>

namespace kex::ir {

// The functions of the module `beam` holds that translate, or none when it
// has no abstract code.
auto importErlangFunctions(const beam::BeamFile& beam) -> std::vector<FunDef>;

// Those of the runtime module `module` in `runtimeDir`, for modules named
// `kex_intrinsic_*`; none for any other, or when the file is missing.
auto importRuntimeFunctions(const std::string& runtimeDir, const std::string& module)
    -> std::vector<FunDef>;

} // namespace kex::ir
