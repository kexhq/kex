#include "block_returns.hxx"

#include "../ir/lower_internal.hxx"
#include "../ir/walk.hxx"
#include "whole_program.hxx"

#include <string>
#include <utility>

namespace kex::backend {

namespace {

using ir::Expr;
using ir::ExprPtr;
using ir::Lambda;

auto expr(auto node) -> ExprPtr {
    auto out = std::make_unique<Expr>();
    out->node = std::move(node);
    return out;
}

auto intrinsic(const std::string& name, std::vector<ExprPtr> args) -> ExprPtr {
    ir::Call call;
    call.module = kIntrinsic;
    call.name = name;
    call.arity = static_cast<int>(args.size());
    call.args = std::move(args);
    return expr(std::move(call));
}

class BlockReturns {
public:
    // The whole of what a `return` directly in it leaves.
    auto writeScope(ExprPtr& body) -> void {
        // No name of a program is like it.
        const auto call = "return:call" + std::to_string(++m_scopes);
        bool isLeft = false;
        write(body, call, false, isLeft);
        if (!isLeft) {
            return;
        }
        Lambda whole;
        whole.params = {call};
        whole.body = std::move(body);
        whole.ownReturnScope = true;
        std::vector<ExprPtr> args;
        args.push_back(expr(std::move(whole)));
        body = intrinsic("return.scope", std::move(args));
    }

private:
    // `isLeft` becomes true where a block in `e` leaves `call`.
    auto write(ExprPtr& e, const std::string& call, bool inBlock, bool& isLeft) -> void {
        if (!e) {
            return;
        }
        if (auto* lambda = std::get_if<Lambda>(&e->node)) {
            if (lambda->ownReturnScope) {
                writeScope(lambda->body);
            } else {
                write(lambda->body, call, true, isLeft);
            }
            return;
        }
        ir::forEachChild(*e, [&](ExprPtr& child) { write(child, call, inBlock, isLeft); });
        if (auto* leaving = std::get_if<ir::Return>(&e->node); leaving && inBlock) {
            isLeft = true;
            std::vector<ExprPtr> args;
            args.push_back(ir::var(call));
            args.push_back(std::move(leaving->value));
            leaving->value = intrinsic("return.leave", std::move(args));
        }
    }

    int m_scopes = 0;
};

} // namespace

auto writeBlockReturns(std::vector<ir::FunDef>& functions) -> void {
    BlockReturns returns;
    for (auto& function : functions) {
        for (auto& clause : function.clauses) {
            returns.writeScope(clause.body);
        }
    }
}

} // namespace kex::backend
