#pragma once
// Makes a function of its own of a loop that is not one for the backends: one
// called from a block, or in the middle of an expression.
//
//   holds(value) = do                       holds(value, limit) = …
//     loop all(list) =                      holds loop1(list, limit) =
//       list.all? { |x| all(x) … limit }      list.all? { |x| holds loop1(x, limit) … limit }
//     all(value)                            … holds loop1(value, limit)
//   end
//
// Any other loop stays in its function, where a round of it is a jump.
#include "../ir/ir.hxx"

#include <vector>

namespace kex::backend {

auto liftInnerLoops(std::vector<ir::FunDef>& functions) -> void;

} // namespace kex::backend
