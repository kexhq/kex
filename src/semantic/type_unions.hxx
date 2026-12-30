#pragma once

#include "../ast/ast.hxx"
#include "imported_interfaces.hxx"

namespace kex::semantic {

// Decides which `type` declarations of plain names are unions of types, and
// records it on each (ast::TypeDef::namesTypes): `type Key = Integer |
// String` holds an Integer or a String, `type Light = Red | Green` declares
// two constructors. The two are written alike, so the names decide: a union
// when every one of them is a type where the declaration stands. One that is
// not makes them all constructors, `Integer` of `Integer | Missing` too.
//
// Runs before anything asks a declaration for its constructors
// (kex::typeConstructors), the first step of an analysis.
auto decideTypeUnions(const ast::Program& program, const ImportedInterfaces* imported) -> void;

} // namespace kex::semantic
