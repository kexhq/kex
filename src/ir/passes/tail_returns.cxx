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

auto node(auto value) -> ExprPtr {
    auto e = std::make_unique<Expr>();
    e->node = std::move(value);
    return e;
}

// What a function wrapped by `wrapPropagateTryError` answers for a failed
// `.try` that threw `error`: `None` for `None`, `Error(error)` for anything
// else, as the wrapper's clauses do. Written as the same choice, so a
// `Result`'s `Error(None)` still answers `None`.
auto propagated(ExprPtr error) -> ExprPtr {
    if (const auto* none = std::get_if<Construct>(&error->node);
        none && none->tag == names::kNoneConstructor && none->args.empty()) {
        return error;
    }
    const auto* named = std::get_if<Var>(&error->node);
    if (!named) {
        std::vector<ExprPtr> args;
        args.push_back(std::move(error));
        return node(Construct{names::kErrorConstructor, std::move(args)});
    }
    Match choice;
    choice.subjects.push_back(node(Var{named->name}));
    MatchClause none;
    auto nonePattern = std::make_unique<Pattern>();
    nonePattern->kind = PatKind::Construct;
    nonePattern->tag = names::kNoneConstructor;
    none.patterns.push_back(std::move(nonePattern));
    none.body = node(Construct{names::kNoneConstructor, {}});
    choice.clauses.push_back(std::move(none));
    MatchClause other;
    auto otherPattern = std::make_unique<Pattern>();
    otherPattern->kind = PatKind::Wild;
    other.patterns.push_back(std::move(otherPattern));
    std::vector<ExprPtr> args;
    args.push_back(std::move(error));
    other.body = node(Construct{names::kErrorConstructor, std::move(args)});
    choice.clauses.push_back(std::move(other));
    return node(std::move(choice));
}

// Every `.try` failure that reaches the propagation wrapper, written as the
// return it stands for. One inside a `trying` body is that `trying`'s, and a
// block's are its own.
auto throwsAsReturns(ExprPtr& e) -> void {
    if (!e) {
        return;
    }
    if (auto* thrown = std::get_if<TryThrow>(&e->node)) {
        e = node(Return{propagated(std::move(thrown->error))});
        return;
    }
    if (std::holds_alternative<Lambda>(e->node)) {
        return;
    }
    if (auto* caught = std::get_if<TryCatch>(&e->node)) {
        for (auto& clause : caught->clauses) {
            throwsAsReturns(clause.body);
        }
        return;
    }
    forEachChild(*e, [](ExprPtr& child) { throwsAsReturns(child); });
}

// A failed `.try` leaves its function as a `return` does: a body wrapped to
// turn its throw into `None` or `Error(e)` gets those returns instead, and
// loses the wrapper, so the returns in tail position become plain values
// with the rest (kexhq/kex#1075). The wrapper catches nothing else.
auto unwrapTryPropagation(ExprPtr& body) -> bool {
    // Defaulted parameters are bound around the wrapper.
    if (auto* let = body ? std::get_if<Let>(&body->node) : nullptr) {
        return unwrapTryPropagation(let->body);
    }
    auto* wrapper = body ? std::get_if<TryCatch>(&body->node) : nullptr;
    if (!wrapper || !wrapper->tryOnly) {
        return false;
    }
    auto inside = std::move(wrapper->body);
    throwsAsReturns(inside);
    body = std::move(inside);
    return true;
}

// Whether `body` is wrapped to turn a failed `.try` into its function's value,
// under any lets of defaulted parameters.
auto hasTryPropagation(const Expr& body) -> bool {
    if (const auto* let = std::get_if<Let>(&body.node)) {
        return let->body && hasTryPropagation(*let->body);
    }
    const auto* wrapper = std::get_if<TryCatch>(&body.node);
    return wrapper && wrapper->tryOnly;
}

// The returns `e` still holds outside its blocks: each one a throw, and its
// function a catch around the body.
auto throwingReturns(const Expr& e) -> int {
    if (std::holds_alternative<Lambda>(e.node)) {
        return 0;
    }
    int count = std::holds_alternative<Return>(e.node) ? 1 : 0;
    forEachChild(e, [&](const ExprPtr& child) {
        if (child) {
            count += throwingReturns(*child);
        }
    });
    return count;
}

// The early returns of one function, made its value where that needs no
// throw. A `return` the emitter still finds keeps its throw and the body its
// catch, so a rewrite that does not apply leaves the code as correct as it
// was.
class TailReturns {
public:
    // A function's whole body. Its failed `.try`s become returns only when
    // every one of them then becomes a plain value: one left as a throwing
    // return would trade the wrapper's catch for the return catch, and that
    // shape around a `trying` inside the body is one erlc's own consistency
    // check rejects (`ambiguous_catch_try_state`). The body is then rewritten
    // as it was before.
    auto body(ExprPtr& e) -> void {
        if (!e) {
            return;
        }
        if (!hasTryPropagation(*e)) {
            tail(e);
            return;
        }
        auto original = cloneExpr(*e);
        const auto before = throwingReturns(*e);
        unwrapTryPropagation(e);
        tail(e);
        if (throwingReturns(*e) > before) {
            e = std::move(original);
            tail(e);
        }
    }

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
            body(lambda->body);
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
        liftSubject(e);
        floatLets(e);
        if (auto* let = std::get_if<Let>(&e->node)) {
            // The leaves first: reading what the rest needs walks all of
            // it, for every let of a long body.
            if (!leavesAllow(let->value)) {
                return false;
            }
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
            if (!leavesAllow(seq->exprs[i])) {
                continue;
            }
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

    // `match S do … end`, where some of S's leaves return, as
    // `let s = S in match s do … end`: S is then a let's value, which hoist
    // takes. A `.try` destructured lowers to such a match
    // (`let (left, rest) = p.integer.try`).
    auto liftSubject(ExprPtr& e) -> void {
        auto* match = std::get_if<Match>(&e->node);
        if (!match || match->subjects.size() != 1 || !match->subjects.front() ||
            std::holds_alternative<Var>(match->subjects.front()->node)) {
            return;
        }
        int returning = 0;
        forEachLeaf(
            match->subjects.front(), [&](ExprPtr& leaf) { returning += isReturn(leaf) ? 1 : 0; });
        if (returning == 0) {
            return;
        }
        auto name = "_ir_S" + std::to_string(m_next++);
        auto subject = std::move(match->subjects.front());
        auto read = std::make_unique<Expr>();
        read->node = Var{name};
        match->subjects.front() = std::move(read);
        auto lifted = std::make_unique<Expr>();
        lifted->node = Let{std::move(name), std::move(subject), std::move(e)};
        e = std::move(lifted);
    }

    // `let a = (let b = X in Y) in Z` as `let b = X in let a = Y in Z`, while
    // Z does not read `b`: the same evaluation order, with X now a let's
    // value in tail position, where a return among its leaves can be hoisted.
    // A `.try` in a constructor's argument lowers to such a nested let
    // (`Ok(Item { name: text.try })`).
    static auto floatLets(ExprPtr& e) -> void {
        while (auto* outer = std::get_if<Let>(&e->node)) {
            auto* inner = outer->value ? std::get_if<Let>(&outer->value->node) : nullptr;
            // With no return in it there is nothing to hoist, and flattening
            // a large value (a long list literal is a chain of lets) for
            // nothing cost time squared in its size.
            if (!inner || !returnsEarly(*outer->value)) {
                return;
            }
            std::set<std::string> read;
            collectFree(*outer->body, {}, read);
            if (read.contains(inner->name)) {
                return;
            }
            auto innerExpr = std::move(outer->value);
            auto& lifted = std::get<Let>(innerExpr->node);
            auto rest = std::make_unique<Expr>();
            rest->node =
                Let{std::move(outer->name), std::move(lifted.body), std::move(outer->body)};
            lifted.body = std::move(rest);
            e = std::move(innerExpr);
        }
    }

    // Whether `value`'s leaves allow moving code into it: some leaf returns,
    // and at most one falls through. A leaf that raises (a fallback clause's
    // mismatch) does neither. Checked before the rest's names are collected,
    // which costs more.
    static auto leavesAllow(ExprPtr& value) -> bool {
        int returning = 0;
        int fallingThrough = 0;
        forEachLeaf(value, [&](ExprPtr& leaf) {
            if (!isMismatch(*leaf)) {
                (isReturn(leaf) ? returning : fallingThrough)++;
            }
        });
        return returning > 0 && fallingThrough <= 1;
    }

    // Whether code reading `read` can move into `value`'s leaves: they allow
    // it, and `value` binds none of `read` over them.
    auto movable(ExprPtr& value, const std::set<std::string>& read) -> bool {
        if (!leavesAllow(value)) {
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
            if (!isReturn(leaf) && !isMismatch(*leaf)) {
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
            pass.body(clause.body);
        }
    }
}

} // namespace kex::ir
