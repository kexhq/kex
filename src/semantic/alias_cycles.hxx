#pragma once
#include "types.hxx"

#include <optional>
#include <string>
#include <unordered_map>

namespace kex::semantic {

// The alias that expanding `identity` comes back to without reaching a type, if
// it does. The expansion goes from alias to alias as expandTypeAliases does, by
// the identity each body holds, and through a union into each member. Through
// structure it is not followed: `type Tree = [Tree]` reaches a list.
auto aliasCycleFrom(
    const std::string& identity, const std::unordered_map<std::string, TypePtr>& aliases)
    -> std::optional<std::string>;

} // namespace kex::semantic
