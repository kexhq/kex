#pragma once
// Makes a loop of a function that builds a list from the front:
//
//   map([], f) = []                       map(list, f) = do
//   map([x | rest], f) =                    first = [none]
//     [f(x) | map(rest, f)]                 map into(list, f, first)
//                                           what follows `first`
//                                         map into([], f, last) = last's rest is []
//                                         map into([x | rest], f, last) = do
//                                           next = [f(x)]
//                                           last's rest is next
//                                           map into(rest, f, next)
//
// BEAM's stack grows with the list, and a browser's ends where a list has some
// ten thousand elements. Nothing else can see a cell before it is complete.
#include "../ir/ir.hxx"

#include <vector>

namespace kex::backend {

// Of a whole program, whose calls have the full names of its functions.
auto buildListsInLoops(std::vector<ir::FunDef>& functions) -> void;

} // namespace kex::backend
