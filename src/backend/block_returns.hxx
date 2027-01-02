#pragma once
// Writes a `return` in a block, which leaves the function the block is written
// in, with two functions of the runtime:
//
//   search(items) = do                  search(items) = return.scope { |call|
//     items.each { |item|                 items.each { |item|
//       return item if item > 5             return return.leave(call, item) if item > 5
//     }                                   }
//     None                                None
//   end                                 }
//
// `return.leave` goes back to that call, whatever is in between. Where the call
// is over, as for a block that was kept, it gives the value, and the block ends
// with it. So every `return` that is left ends what it is directly in.
#include "../ir/ir.hxx"

#include <vector>

namespace kex::backend {

auto writeBlockReturns(std::vector<ir::FunDef>& functions) -> void;

} // namespace kex::backend
