#pragma once

// Compile-time code, checked before it runs: the sandbox that evaluates a `compiled do` block reads the
// checker's answers as every other walker run does.

#include "hir.hxx"
#include "../semantic/analyzer.hxx"

#include <memory>
#include <vector>

namespace kex::hir {

// A program checked for the walker that runs it: the answers, keyed by the
// program's own nodes, and the analysis they were read from.
struct CheckedProgram {
    std::unique_ptr<semantic::Analyzer> analyzer;
    std::unique_ptr<Program> program;
    // checkCompileTime: the errors in what makes the blocks' constants.
    std::vector<semantic::Diagnostic> constantErrors;
};

// Checks `program` silently, its `compiled do` blocks lent to it for the
// check as the items they read as and given back afterwards: a top-level
// block's declarations as top-level declarations and each statement as a
// top-level statement; a module's block's declarations as the module's, and
// its statements, in order, as one function body of the module.
//
// The errors in the constants and statements are kept: the expansion leaves
// only the values they made, so no later check sees them (kexhq/kex#1611). Other
// errors are dropped. Before generation, code outside the blocks may call what
// they have yet to generate, and the functions and types in them are checked
// with the expanded program.
//
// `modules` are the declarations of the other files `program` uses, lent to it
// for the check too. Without them, what those files declare is unknown.
//
// Expansion checks before running a block and before collapsing, which runs
// what generation produced.
auto checkCompileTime(
    ast::Program& program,
    const semantic::ImportedInterfaces* interfaces,
    std::vector<ast::TopLevelItem> modules = {}) -> std::unique_ptr<CheckedProgram>;

// Reads the `compiled do` blocks of `program` as the items they are written as,
// the way checkCompileTime lends them, for good: what tooling asks about the
// names in a block, which expansion replaces by what the block made.
auto readAsWritten(ast::Program& program) -> void;

// Checks `program` silently as it stands, for a walker given a program no one
// checked (a module it loads, a test harness, an embedder): every program the
// walker runs is checked first, in every process anew. A check takes
// milliseconds, and `save` (persist.hxx) leaves out answers that code
// written by users needs: reading one back changed what programs do.
auto checkSilently(const ast::Program& program, const semantic::ImportedInterfaces* interfaces)
    -> std::unique_ptr<CheckedProgram>;

} // namespace kex::hir
