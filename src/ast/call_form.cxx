#include "call_form.hxx"
#include "walk.hxx"
#include <functional>
#include <utility>

namespace kex::ast {

auto callOnFirstArgument(Expr& call) -> void {
    auto written = std::move(std::get<FunctionCall>(call.kind));
    DotCall onFirst;
    onFirst.receiver = std::move(written.args.front());
    written.args.erase(written.args.begin());
    onFirst.name = std::move(written.name);
    onFirst.args = std::move(written.args);
    onFirst.namedArgs = std::move(written.namedArgs);
    onFirst.block = std::move(written.block);
    onFirst.targetType = std::move(written.targetType);
    onFirst.parenthesized = true;
    onFirst.nameLocation = call.location;
    onFirst.firstArgumentForm = true;
    call.kind = std::move(onFirst);
}

auto restoreWrittenCalls(const Program& program) -> void {
    const std::function<void(const Expr&)> restore = [&](const Expr& expr) {
        // `push!(xs, 1)` is parsed as the call on `xs`, and stays it.
        if (const auto* call = std::get_if<DotCall>(&expr.kind);
            call && call->firstArgumentForm && !call->mutating) {
            // The caller holds the Program mutably, as for what the checker notes on the tree.
            auto& node = const_cast<Expr&>(expr);
            auto onFirst = std::move(std::get<DotCall>(node.kind));
            FunctionCall written;
            written.name = std::move(onFirst.name);
            written.args = std::move(onFirst.args);
            written.args.insert(written.args.begin(), std::move(onFirst.receiver));
            written.namedArgs = std::move(onFirst.namedArgs);
            written.block = std::move(onFirst.block);
            written.targetType = std::move(onFirst.targetType);
            node.kind = std::move(written);
        }
        forEachChild(expr, [&](const ExprPtr& child) {
            if (child) {
                restore(*child);
            }
        });
    };
    forEachBodyExpr(program, restore);
}

} // namespace kex::ast
