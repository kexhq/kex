#include "inner_loops.hxx"

#include "../ir/lower_internal.hxx"
#include "../ir/walk.hxx"
#include "emitting.hxx"
#include "whole_program.hxx"

#include <functional>
#include <iterator>
#include <set>
#include <string>
#include <utility>

namespace kex::backend {

namespace {

using ir::Call;
using ir::Expr;
using ir::ExprPtr;
using ir::LetRec;
using Names = std::set<std::string>;

auto addNames(const ir::Pattern& pattern, Names& names) -> void {
    names.insert(pattern.name);
    names.insert(pattern.alias);
    for (const auto& part : pattern.args) {
        addNames(*part, names);
    }
    if (pattern.rest) {
        addNames(*pattern.rest, names);
    }
}

// What is in `e` that names a value or gives one a name.
struct Mentions {
    Names free;  // of a value from outside
    Names bound; // given in it

    auto look(const Expr& e, const Names& known) -> void {
        if (const auto* name = std::get_if<ir::Var>(&e.node)) {
            if (!known.contains(name->name)) {
                free.insert(name->name);
            }
        } else if (const auto* let = std::get_if<ir::Let>(&e.node)) {
            look(*let->value, known);
            look(*let->body, with(known, {let->name}));
        } else if (const auto* lambda = std::get_if<ir::Lambda>(&e.node)) {
            look(*lambda->body, with(known, {lambda->params.begin(), lambda->params.end()}));
        } else if (const auto* local = std::get_if<LetRec>(&e.node)) {
            look(*local->funBody, with(known, {local->params.begin(), local->params.end()}));
            look(*local->contBody, known);
        } else if (const auto* match = std::get_if<ir::Match>(&e.node)) {
            for (const auto& subject : match->subjects) {
                look(*subject, known);
            }
            lookAtClauses(match->clauses, known);
        } else if (const auto* attempt = std::get_if<ir::TryCatch>(&e.node)) {
            look(*attempt->body, known);
            lookAtClauses(attempt->clauses, known);
        } else if (const auto* receive = std::get_if<ir::Receive>(&e.node)) {
            for (const auto& clause : receive->clauses) {
                Names names;
                addNames(*clause.pattern, names);
                if (receive->senderVar) {
                    names.insert(*receive->senderVar);
                }
                const auto inner = with(known, names);
                lookAt(clause.guard, inner);
                look(*clause.body, inner);
            }
            lookAt(receive->timeout, known);
            lookAt(receive->afterBody, known);
        } else {
            ir::forEachChild(e, [&](const ExprPtr& child) {
                if (child) {
                    look(*child, known);
                }
            });
        }
    }

private:
    auto lookAt(const std::optional<ExprPtr>& e, const Names& known) -> void {
        if (e && *e) {
            look(**e, known);
        }
    }
    auto lookAtClauses(const std::vector<ir::MatchClause>& clauses, const Names& known) -> void {
        for (const auto& clause : clauses) {
            Names names;
            for (const auto& pattern : clause.patterns) {
                addNames(*pattern, names);
            }
            const auto inner = with(known, names);
            lookAt(clause.guard, inner);
            look(*clause.body, inner);
        }
    }
    auto with(Names known, const Names& names) -> Names {
        known.insert(names.begin(), names.end());
        bound.insert(names.begin(), names.end());
        return known;
    }
};

// Whether another loop inside hides `local`.
auto isHiddenIn(const Expr& e, const LetRec& local) -> bool {
    const auto* other = std::get_if<LetRec>(&e.node);
    return other && other->name == local.name && other->params.size() == local.params.size();
}

// Whether every call of `local` in `e` is the last thing done, as `e` is where
// `isLast`, and not in a block.
auto isJumpedTo(const Expr& e, const LetRec& local, bool isLast) -> bool {
    if (isHiddenIn(e, local)) {
        return true;
    }
    const auto* call = std::get_if<Call>(&e.node);
    if (call && calls(*call, local) && !isLast) {
        return false;
    }
    // What is last where `e` is; all else is not.
    std::set<const Expr*> last;
    if (const auto* let = std::get_if<ir::Let>(&e.node)) {
        last = {let->body.get()};
    } else if (const auto* seq = std::get_if<ir::Seq>(&e.node); seq && !seq->exprs.empty()) {
        last = {seq->exprs.back().get()};
    } else if (const auto* match = std::get_if<ir::Match>(&e.node)) {
        for (const auto& clause : match->clauses) {
            last.insert(clause.body.get());
        }
    } else if (const auto* attempt = std::get_if<ir::TryCatch>(&e.node)) {
        last = {attempt->body.get()};
        for (const auto& clause : attempt->clauses) {
            last.insert(clause.body.get());
        }
    } else if (const auto* other = std::get_if<LetRec>(&e.node)) {
        last = {other->funBody.get(), other->contBody.get()};
    } else if (const auto* leaving = std::get_if<ir::Return>(&e.node)) {
        last = {leaving->value.get()};
    } else if (const auto* op = std::get_if<ir::Intrinsic>(&e.node); op && connective(op->op)) {
        last = {op->args.back().get()};
    }
    bool isJumped = true;
    ir::forEachChild(e, [&](const ExprPtr& child) {
        isJumped =
            isJumped && (!child || isJumpedTo(*child, local, isLast && last.contains(child.get())));
    });
    return isJumped;
}

// Whether `e` leaves the function, or goes to a loop around it.
auto leaves(const Expr& e, const std::vector<const LetRec*>& around) -> bool {
    if (std::holds_alternative<ir::Return>(e.node)) {
        return true;
    }
    if (std::holds_alternative<ir::Lambda>(e.node)) {
        return ir::anyChild(e, [&](const ExprPtr& body) {
            const auto inBlock = [&](const auto& self, const Expr& each) -> bool {
                const auto* call = std::get_if<Call>(&each.node);
                return (call &&
                        std::ranges::any_of(
                            around, [&](const auto* loop) { return calls(*call, *loop); })) ||
                       ir::anyChild(
                           each, [&](const ExprPtr& child) { return child && self(self, *child); });
            };
            return body && inBlock(inBlock, *body);
        });
    }
    const auto* call = std::get_if<Call>(&e.node);
    if (call &&
        std::ranges::any_of(around, [&](const auto* loop) { return calls(*call, *loop); })) {
        return true;
    }
    return ir::anyChild(e, [&](const ExprPtr& child) { return child && leaves(*child, around); });
}

class InnerLoops {
public:
    auto run(std::vector<ir::FunDef>& functions) -> void {
        for (std::size_t i = 0; i < functions.size(); i++) {
            m_function = functions[i].name;
            m_count = 0;
            for (auto& clause : functions[i].clauses) {
                lift(clause.body);
            }
            // They may have loops of their own, which are looked at later.
            std::ranges::move(m_lifted, std::back_inserter(functions));
            m_lifted.clear();
        }
    }

private:
    auto lift(ExprPtr& e) -> void {
        if (!e) {
            return;
        }
        if (auto* local = std::get_if<LetRec>(&e->node); local && mustLift(*local)) {
            Mentions mentions;
            mentions.look(*local->funBody, {local->params.begin(), local->params.end()});
            const auto free = mentions.free;
            mentions.look(*local->contBody, {});
            const bool isClear = std::ranges::none_of(
                free, [&](const auto& name) { return mentions.bound.contains(name); });
            if (isClear) {
                auto rest = moveOut(*local, free);
                e = std::move(rest);
                lift(e);
                return;
            }
        }
        const auto* around = std::get_if<LetRec>(&e->node);
        if (around) {
            m_around.push_back(around);
        }
        ir::forEachChild(*e, [&](ExprPtr& child) { lift(child); });
        if (around) {
            m_around.pop_back();
        }
    }

    auto mustLift(const LetRec& local) const -> bool {
        return !(isJumpedTo(*local.contBody, local, true) &&
                 isJumpedTo(*local.funBody, local, true)) &&
               !leaves(*local.funBody, m_around);
    }

    // What is left where `local` was. `outer` are the names it uses from there.
    auto moveOut(LetRec& local, const Names& outer) -> ExprPtr {
        const auto name = m_function + " loop" + std::to_string(++m_count);
        goTo(*local.funBody, local, name, outer);
        goTo(*local.contBody, local, name, outer);
        ir::FunDef function;
        ir::FunClause clause;
        const auto take = [&](const std::string& param) {
            auto pattern = std::make_unique<ir::Pattern>(ir::Pattern{ir::PatKind::Var});
            pattern->name = param;
            clause.params.push_back(std::move(pattern));
        };
        std::ranges::for_each(local.params, take);
        std::ranges::for_each(outer, take);
        clause.body = std::move(local.funBody);
        function.name = name;
        function.arity = static_cast<int>(clause.params.size());
        function.clauses.push_back(std::move(clause));
        m_lifted.push_back(std::move(function));
        return std::move(local.contBody);
    }

    static auto goTo(Expr& e, const LetRec& local, const std::string& name, const Names& outer)
        -> void {
        if (isHiddenIn(e, local)) {
            return;
        }
        ir::forEachChild(e, [&](ExprPtr& child) {
            if (child) {
                goTo(*child, local, name, outer);
            }
        });
        if (auto* call = std::get_if<Call>(&e.node); call && calls(*call, local)) {
            call->name = name;
            for (const auto& each : outer) {
                call->args.push_back(ir::var(each));
            }
            call->arity = static_cast<int>(call->args.size());
        }
    }

    std::string m_function;
    int m_count = 0;
    std::vector<const LetRec*> m_around;
    std::vector<ir::FunDef> m_lifted;
};

} // namespace

auto liftInnerLoops(std::vector<ir::FunDef>& functions) -> void {
    InnerLoops().run(functions);
}

} // namespace kex::backend
