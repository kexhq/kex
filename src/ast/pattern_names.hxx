#pragma once

#include "ast.hxx"

#include <string>
#include <vector>

namespace kex::ast {

// The names a pattern binds, in source order, `_` left out: `x`, the
// elements of a tuple, list or constructor pattern, a list's rest and a
// record pattern's fields (`let { name, age } = user` binds both).
auto collectPatternNames(const Pattern& pattern, std::vector<std::string>& names) -> void;

} // namespace kex::ast
