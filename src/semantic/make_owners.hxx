#pragma once
#include "../ast/ast.hxx"
#include "types.hxx"

#include <functional>
#include <string>
#include <vector>

namespace kex::semantic {

// The types a `make` target covers, one per member of a union target (`make
// Float | Integer`): each as written (`String`, `List`, `Optional`, `Number`),
// a declared type by its identity instead (`Units.SI.SIPrefix`). A transparent
// alias is the type it stands for, named as that type written directly would
// be: `make Name` (`type Name = String`) is `String`, an alias of a list or a
// map is `List` or `Map`, and one of a tuple has no name, as `make (A, B)`.
// One of a union (`type Place = String | Local`) is each of its members.
// `typeValueOwner` names the owner of a `make Type<Point>` (empty when the
// target is no type value of one type).
auto makeOwnerNames(
    const ast::TypeExprPtr& written,
    const TypePtr& target,
    const std::function<std::string(const TypePtr&)>& typeValueOwner) -> std::vector<std::string>;

} // namespace kex::semantic
