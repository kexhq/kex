#include "tail_returns.hxx"

#include "../clone.hxx"
#include "../walk.hxx"

#include <map>
#include <set>
#include <string>
#include <utility>

namespace kex::ir {

namespace {

auto isReturn(const ExprPtr& e) -> bool {
    const auto* r = e ? std::get_if<Return>(&e->node) : nullptr;
    return r && r->value;
}

// Calls `f` on each place `e`'s value comes from: through a Let's body, a
// Seq's last expression, every match clause's body and a LetRec's
// continuation. Any other node is such a place itself.
template <typename F>
auto forEachLeaf(ExprPtr& e, F&& f) -> void {
    if (!e) {
        return;
    }
    if (auto* let = std::get_if<Let>(&e->node)) {
        forEachLeaf(let->body, f);
        return;
    }
    if (auto* seq = std::get_if<Seq>(&e->node); seq && !seq->exprs.empty()) {
        forEachLeaf(seq->exprs.back(), f);
        return;
    }
    if (auto* match = std::get_if<Match>(&e->node)) {
        for (auto& clause : match->clauses) {
            forEachLeaf(clause.body, f);
        }
        return;
    }
    if (auto* letRec = std::get_if<LetRec>(&e->node)) {
        forEachLeaf(letRec->contBody, f);
        return;
    }
    f(e);
}

// The names `e` binds over its leaves: what code moved to a leaf would see
// besides what it saw before.
auto boundOverLeaves(const Expr& e, std::set<std::string>& out) -> void {
    if (const auto* let = std::get_if<Let>(&e.node)) {
        out.insert(let->name);
        if (let->body) {
            boundOverLeaves(*let->body, out);
        }
    } else if (const auto* seq = std::get_if<Seq>(&e.node); seq && !seq->exprs.empty()) {
        if (seq->exprs.back()) {
            boundOverLeaves(*seq->exprs.back(), out);
        }
    } else if (const auto* match = std::get_if<Match>(&e.node)) {
        for (const auto& clause : match->clauses) {
            for (const auto& pattern : clause.patterns) {
                if (pattern) {
                    bindPattern(*pattern, out);
                }
            }
            if (clause.body) {
                boundOverLeaves(*clause.body, out);
            }
        }
    } else if (const auto* letRec = std::get_if<LetRec>(&e.node)) {
        out.insert(letRec->name);
        if (letRec->contBody) {
            boundOverLeaves(*letRec->contBody, out);
        }
    }
}

// The early returns of one function, made its value where that needs no
// throw. A `return` the emitter still finds keeps its throw and the body its
// catch, so a rewrite that does not apply leaves the code as correct as it
// was.
class TailReturns {
public:
    // `e`'s value is the function's value.
    auto tail(ExprPtr& e) -> void {
        if (!e) {
            return;
        }
        if (isReturn(e)) {
            auto value = std::move(std::get<Return>(e->node).value);
            e = std::move(value);
            tail(e);
            return;
        }
        if (hoist(e)) {
            tail(e);
            return;
        }
        if (auto* let = std::get_if<Let>(&e->node)) {
            inner(let->value);
            tail(let->body);
        } else if (auto* seq = std::get_if<Seq>(&e->node); seq && !seq->exprs.empty()) {
            for (size_t i = 0; i + 1 < seq->exprs.size(); i++) {
                inner(seq->exprs[i]);
            }
            tail(seq->exprs.back());
        } else if (auto* match = std::get_if<Match>(&e->node)) {
            for (auto& subject : match->subjects) {
                inner(subject);
            }
            for (auto& clause : match->clauses) {
                if (clause.guard) {
                    inner(*clause.guard);
                }
                tail(clause.body);
            }
        } else if (auto* letRec = std::get_if<LetRec>(&e->node)) {
            // The loop function's returns leave the enclosing function from
            // inside a call: they keep their throw.
            inner(letRec->funBody);
            tail(letRec->contBody);
        } else {
            inner(e);
        }
    }

    // `e`'s value is not the function's: only a named local function inside
    // it, a return scope of its own, is looked into.
    auto inner(ExprPtr& e) -> void {
        if (!e) {
            return;
        }
        if (auto* lambda = std::get_if<Lambda>(&e->node); lambda && lambda->ownReturnScope) {
            tail(lambda->body);
            return;
        }
        forEachChild(*e, [&](ExprPtr& child) { inner(child); });
    }

private:
    // `let x = V in B`, or `V` followed by more of a Seq, in tail position,
    // where some of V's leaves return: each returning leaf already gives the
    // function's value, so the rest moves into V's one leaf that falls
    // through, and V takes the place of the whole. Not done when more than
    // one leaf falls through (the rest would be copied) or when a name V
    // binds over its leaves would capture one the rest reads.
    auto hoist(ExprPtr& e) -> bool {
        if (auto* let = std::get_if<Let>(&e->node)) {
            std::set<std::string> read;
            collectFree(*let->body, {}, read);
            if (!movable(let->value, read)) {
                return false;
            }
            auto value = std::move(let->value);
            auto name = std::move(let->name);
            auto body = std::move(let->body);
            freshenLeafBindings(value);
            placeRest(value, [&](ExprPtr leaf) {
                auto bound = std::make_unique<Expr>();
                bound->node = Let{std::move(name), std::move(leaf), std::move(body)};
                return bound;
            });
            e = std::move(value);
            return true;
        }
        auto* seq = std::get_if<Seq>(&e->node);
        if (!seq || seq->exprs.size() < 2) {
            return false;
        }
        for (size_t i = 0; i + 1 < seq->exprs.size(); i++) {
            std::set<std::string> read;
            for (size_t j = i + 1; j < seq->exprs.size(); j++) {
                if (seq->exprs[j]) {
                    collectFree(*seq->exprs[j], {}, read);
                }
            }
            if (!movable(seq->exprs[i], read)) {
                continue;
            }
            Seq rest;
            for (size_t j = i + 1; j < seq->exprs.size(); j++) {
                rest.exprs.push_back(std::move(seq->exprs[j]));
            }
            auto restExpr = std::make_unique<Expr>();
            restExpr->node = std::move(rest);
            auto value = std::move(seq->exprs[i]);
            freshenLeafBindings(value);
            placeRest(value, [&](ExprPtr leaf) {
                auto& tail = std::get<Seq>(restExpr->node).exprs;
                tail.insert(tail.begin(), std::move(leaf));
                return std::move(restExpr);
            });
            seq->exprs.resize(i);
            if (seq->exprs.empty()) {
                e = std::move(value);
            } else {
                seq->exprs.push_back(std::move(value));
            }
            return true;
        }
        return false;
    }

    // Whether code reading `read` can move into `value`'s leaves: some leaf
    // returns, at most one does not, and `value` binds none of `read` over
    // its leaves.
    auto movable(ExprPtr& value, const std::set<std::string>& read) -> bool {
        int returning = 0;
        int fallingThrough = 0;
        forEachLeaf(value, [&](ExprPtr& leaf) { (isReturn(leaf) ? returning : fallingThrough)++; });
        if (returning == 0 || fallingThrough > 1) {
            return false;
        }
        std::set<std::string> bound;
        boundOverLeaves(*value, bound);
        std::set<std::string> free;
        collectFree(*value, {}, free);
        for (const auto& name : bound) {
            if (read.contains(name) || free.contains(name)) {
                return false;
            }
        }
        return true;
    }

    // Gives every name `value` binds over its leaves a fresh one, all
    // through `value`. The rest moves into a leaf, inside those bindings, and
    // its own bindings may share a name with them (every `Ok(value) => value`
    // arm binds `Value`): one nested in another of the same name breaks the
    // IR's unique names, and erlc then read an outer alias of `Value` as the
    // inner one. None of these names is free in `value` (movable), so the
    // renaming keeps its meaning.
    auto freshenLeafBindings(ExprPtr& value) -> void {
        std::set<std::string> bound;
        boundOverLeaves(*value, bound);
        if (bound.empty()) {
            return;
        }
        std::map<std::string, std::string> fresh;
        for (const auto& name : bound) {
            fresh.emplace(name, name + "_ir_R" + std::to_string(m_next++));
        }
        value = cloneExpr(*value, [&](const std::string& name) {
            const auto it = fresh.find(name);
            return it == fresh.end() ? name : it->second;
        });
    }

    int m_next = 0;

    // Puts what `around` makes of `value`'s one falling-through leaf in its
    // place; with none, the rest is never reached and is dropped.
    template <typename Around>
    static auto placeRest(ExprPtr& value, Around&& around) -> void {
        forEachLeaf(value, [&](ExprPtr& leaf) {
            if (!isReturn(leaf)) {
                leaf = around(std::move(leaf));
            }
        });
    }
};

} // namespace

auto tailReturns(Module& module) -> void {
    TailReturns pass;
    for (auto& function : module.functions) {
        for (auto& clause : function.clauses) {
            if (clause.guard) {
                pass.inner(*clause.guard);
            }
            pass.tail(clause.body);
        }
    }
}

} // namespace kex::ir
