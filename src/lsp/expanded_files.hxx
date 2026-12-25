#pragma once

#include "../ast/ast.hxx"
#include "../semantic/analyzer.hxx"
#include "../semantic/imported_interfaces.hxx"

#include <optional>
#include <string>
#include <vector>

// Files with their `compiled do` blocks run, kept between analyses. A document
// is checked with every module it reaches, and running their compile-time code
// again took seconds at each keystroke.
namespace kex::lsp {

// `path` as a string that is never freed: a syntax tree's locations point
// into it, and a kept tree outlives whoever read the file.
auto keptPath(const std::string& path) -> const std::string&;

// The expanded program of `path`, if it was kept for this very source and no
// file it was made from has changed since.
auto recallExpanded(
    const std::string& path,
    const std::string& source,
    const std::vector<std::string>& moduleRoots,
    const semantic::ImportedInterfaces* interfaces) -> std::optional<ast::Program>;

// Expands `program`, parsed from `source` with keptPath(path), and keeps what
// it became if nothing was wrong with it. A program with parse errors is not
// kept: they are not in the tree.
auto expandAndKeep(
    ast::Program& program,
    const std::string& path,
    const std::string& source,
    bool parsedCleanly,
    const std::vector<std::string>& moduleRoots,
    const semantic::ImportedInterfaces* interfaces,
    std::vector<semantic::Diagnostic>& diagnostics) -> bool;

} // namespace kex::lsp
