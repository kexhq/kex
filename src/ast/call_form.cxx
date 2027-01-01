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
    onFirst.parenthesized = written.dotForm ? written.dotForm->parenthesized : true;
    onFirst.nameLocation = written.dotForm ? written.dotForm->nameLocation : call.location;
    onFirst.firstArgumentForm = !written.dotForm;
    call.kind = std::move(onFirst);
}

auto callPlainFunction(Expr& call) -> void {
    auto onFirst = std::move(std::get<DotCall>(call.kind));
    FunctionCall plain;
    plain.name = std::move(onFirst.name);
    plain.args = std::move(onFirst.args);
    plain.args.insert(plain.args.begin(), std::move(onFirst.receiver));
    plain.namedArgs = std::move(onFirst.namedArgs);
    plain.block = std::move(onFirst.block);
    plain.targetType = std::move(onFirst.targetType);
    if (!onFirst.firstArgumentForm) {
        plain.dotForm = {onFirst.nameLocation, onFirst.parenthesized};
    }
    call.kind = std::move(plain);
}

auto restoreWrittenCalls(const Program& program) -> void {
    const std::function<void(const Expr&)> restore = [&](const Expr& expr) {
        // The caller holds the Program mutably, as for what the checker notes on the tree.
        auto& node = const_cast<Expr&>(expr);
        // `push!(xs, 1)` is parsed as the call on `xs`, and stays it.
        if (const auto* call = std::get_if<DotCall>(&expr.kind);
            call && call->firstArgumentForm && !call->mutating) {
            callPlainFunction(node);
        } else if (const auto* plain = std::get_if<FunctionCall>(&expr.kind);
                   plain && plain->dotForm) {
            callOnFirstArgument(node);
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
