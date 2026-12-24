#pragma once
// The simplified lowerings of calls: a call into the runtime that, on the
// arguments a checked program passes it, is plain Erlang arithmetic or a
// comparison, written out so that `simplify` can fold it and inline its
// callers (passes/simplify.hxx).
//
// Each lowering is one entry of a registry, by the called function's module,
// name and arity, with what it does beside it. `simplify` looks a call up
// once; there is no list of special cases in the pass.
#include "../ir.hxx"

#include <functional>
#include <optional>
#include <string>

namespace kex::ir {

// What a lowering needs from the pass that applies it.
struct CallRewriteContext {
    // A name no other binding in the function has, built from `base`.
    std::function<std::string(const std::string& base)> fresh;
};

// The call's replacement, or null when this call is not one the lowering
// covers (a divisor that may be zero, say): the call then stays as written.
// The replacement must not be able to fail on what a checked program passes.
using CallRewrite = ExprPtr (*)(const Call& call, CallRewriteContext& context);

// The lowering registered for `module:name/arity`, or null.
auto findCallRewrite(const std::string& module, const std::string& name, std::size_t arity)
    -> CallRewrite;

// The bit position a literal names, when it is one an operation on bits can
// be written out for: not negative, which `Bits` refuses, and small enough
// that `1 bsl position` is a number to compute here and cannot reach the
// size the BEAM refuses. None for any other expression.
auto literalBitPosition(const ExprPtr& e) -> std::optional<unsigned long>;

} // namespace kex::ir
