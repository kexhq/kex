#pragma once

// A program's own module named like a standard-library module shadows it.
//
// `module Console do let label = "x" end` in a program makes `Console` that
// module throughout the program: `Console.label` is its function, and
// `Console.enabled?` is not found rather than reaching the stdlib's. The same
// holds for a module file of the program's (lib/parsing.kex declaring
// `module Parsing`), for a nested stdlib module (`module Data.Set`), and for
// prelude and opt-in modules alike. A stdlib module added later can then never
// break a program that already has a module of that name.
//
// The stdlib's module still exists: the stdlib's own code uses it (JSON is
// written with Parsing), on the walker and on BEAM. So the program's module
// gets an identity of its own inside the compiler. Each of the program's own
// files is rewritten once, right after it is parsed (compiled::expand, which
// every mode runs): the module's declaration, and every place the file names
// it as a module, get names::kShadowMark after the shadowed name,
// `Console~program`. From there it is an ordinary program module to the
// checker, the walker (whose environment is shared with the stdlib's code) and
// BEAM (`Kex.Console~program`, beside the stdlib's `Kex.Console`). What is
// shown to a person drops the mark (names::unmarked).
//
// Within the program the stdlib's module is then unreachable: the program
// gave the name to its own module, and Kex has no path that names the
// stdlib's root. Renaming the program's module brings it back.

#include <string>
#include <vector>

namespace kex::ast {
struct Program;
}

namespace kex::module {

// Whether `path` names a module of the standard library: one with a file of
// its own there (`Bits`, `Data.Set`), or declared inside the file of a module
// enclosing it (`Data.Set.UnorderedSet`).
auto isStandardLibraryModule(const std::string& path) -> bool;

// Marks, in `program` (parsed from `sourcePath`), every module the program
// itself has under a standard-library module's name: declared in `program`,
// or the header of a program file under `roots`. Nothing for a stdlib source.
// Idempotent, so a program expanded twice is marked once.
auto shadowStandardLibraryModules(
    ast::Program& program, const std::string& sourcePath, const std::vector<std::string>& roots)
    -> void;

} // namespace kex::module
