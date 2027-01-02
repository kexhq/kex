#include "unpack_state.hxx"

#include "../clone.hxx"
#include "../walk.hxx"

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace kex::ir {

namespace {

// A function's parameters one after another: a tuple in a tuple is two rounds.
constexpr int kMaxRounds = 4;
// A wider tuple is rare, and each element is an argument of every recursion.
constexpr std::size_t kMostElements = 8;

auto exprOf(auto node) -> ExprPtr {
    auto e = std::make_unique<Expr>();
    e->node = std::move(node);
    return e;
}

auto isVar(const ExprPtr& e, const std::string& name) -> bool {
    const auto* v = e ? std::get_if<Var>(&e->node) : nullptr;
    return v && v->name == name;
}

auto isAtomic(const ExprPtr& e) -> bool {
    return e && (std::holds_alternative<Var>(e->node) || std::holds_alternative<Lit>(e->node));
}

auto readsVar(const Expr& e, const std::string& name) -> bool {
    const auto* v = std::get_if<Var>(&e.node);
    return (v && v->name == name) ||
           anyChild(e, [&](const ExprPtr& c) { return readsVar(*c, name); });
}

auto isCallOf(const Expr& e, const FunDef& fn) -> const Call* {
    const auto* call = std::get_if<Call>(&e.node);
    return call && call->module.empty() && call->name == fn.name && call->arity == fn.arity
               ? call
               : nullptr;
}

auto callsTo(const Expr& e, const FunDef& fn) -> std::size_t {
    std::size_t n = isCallOf(e, fn) ? 1 : 0;
    forEachChild(e, [&](const ExprPtr& c) {
        if (c) {
            n += callsTo(*c, fn);
        }
    });
    return n;
}

// The elements of a tuple pattern that takes any tuple of its size apart.
auto elementsOf(const Match& match, const std::string& name) -> const std::vector<PatternPtr>* {
    if (match.subjects.size() != 1 || !isVar(match.subjects[0], name) || match.clauses.empty()) {
        return nullptr;
    }
    const auto& clause = match.clauses.front();
    if ((clause.guard && *clause.guard) || clause.patterns.size() != 1 || !clause.patterns[0] ||
        !clause.body) {
        return nullptr;
    }
    const auto& p = *clause.patterns[0];
    if (p.kind != PatKind::Tuple || !p.alias.empty() || p.args.empty() ||
        p.args.size() > kMostElements) {
        return nullptr;
    }
    for (const auto& arg : p.args) {
        if (!arg || !arg->alias.empty() ||
            (arg->kind != PatKind::Var && arg->kind != PatKind::Wild)) {
            return nullptr;
        }
    }
    return &p.args;
}

auto tupleSize(const Expr& e, const std::string& name) -> std::size_t {
    if (const auto* match = std::get_if<Match>(&e.node)) {
        if (const auto* elements = elementsOf(*match, name)) {
            return elements->size();
        }
    }
    std::size_t size = 0;
    forEachChild(e, [&](const ExprPtr& c) {
        if (c && size == 0) {
            size = tupleSize(*c, name);
        }
    });
    return size;
}

// The copy of one function that takes the elements of its parameter `index`.
class Unpacking {
public:
    Unpacking(const FunDef& fn, std::size_t index, std::size_t size, std::string name)
        : m_fn(fn),
          m_index(index),
          m_size(size),
          m_name(std::move(name)),
          m_param(fn.clauses.front().params[index]->name) {}

    auto make() -> std::optional<FunDef> {
        const auto& source = m_fn.clauses.front();
        FunClause clause;
        for (std::size_t i = 0; i < source.params.size(); ++i) {
            if (i != m_index) {
                clause.params.push_back(clonePattern(*source.params[i]));
                continue;
            }
            for (std::size_t k = 0; k < m_size; ++k) {
                auto p = std::make_unique<Pattern>();
                p->kind = PatKind::Var;
                p->name = element(k);
                clause.params.push_back(std::move(p));
            }
        }
        clause.result = source.result;
        clause.body = cloneExpr(*source.body);
        if (!rewrite(clause.body)) {
            return std::nullopt;
        }
        FunDef out;
        out.name = m_name;
        out.arity = m_fn.arity - 1 + static_cast<int>(m_size);
        out.exported = false;
        out.pureCopy = m_fn.pureCopy;
        out.declaringModule = m_fn.declaringModule;
        out.clauses.push_back(std::move(clause));
        return out;
    }

    // `call` with the elements in place of the tuple they are of.
    auto redirect(Call& call, const std::vector<ExprPtr>& elements) const -> void {
        std::vector<ExprPtr> args;
        for (std::size_t i = 0; i < call.args.size(); ++i) {
            if (i != m_index) {
                args.push_back(std::move(call.args[i]));
                continue;
            }
            for (const auto& e : elements) {
                args.push_back(cloneExpr(*e));
            }
        }
        call.args = std::move(args);
        call.arity = static_cast<int>(call.args.size());
        call.name = m_name;
    }

private:
    auto element(std::size_t k) const -> std::string {
        return m_param + "_el" + std::to_string(k);
    }

    auto ownElements() const -> std::vector<ExprPtr> {
        std::vector<ExprPtr> out;
        for (std::size_t k = 0; k < m_size; ++k) {
            out.push_back(var(element(k)));
        }
        return out;
    }

    // `e`, where a value is worked out (never an operand), without the
    // parameter; false for a use of it that needs the tuple.
    auto rewrite(ExprPtr& e) -> bool {
        if (isVar(e, m_param)) {
            e = exprOf(MakeTuple{ownElements()});
            return true;
        }
        if (isCallOf(*e, m_fn)) {
            auto& call = std::get<Call>(e->node);
            const auto& state = call.args[m_index];
            if (isVar(state, m_param)) {
                redirect(call, ownElements());
            } else if (const auto* tuple = tupleOf(state)) {
                redirect(call, cloned(*tuple));
            } else {
                return false;
            }
            return !uses(*e);
        }
        if (auto* match = std::get_if<Match>(&e->node)) {
            if (const auto* patterns = elementsOf(*match, m_param);
                patterns && patterns->size() == m_size) {
                auto body = std::move(match->clauses.front().body);
                for (std::size_t k = m_size; k-- > 0;) {
                    const auto& p = *(*patterns)[k];
                    if (p.kind == PatKind::Var) {
                        body = exprOf(Let{p.name, var(element(k)), std::move(body), p.proven});
                    }
                }
                e = std::move(body);
                return rewrite(e);
            }
            for (const auto& s : match->subjects) {
                if (!s || uses(*s)) {
                    return false;
                }
            }
            for (auto& c : match->clauses) {
                if ((c.guard && *c.guard && uses(**c.guard)) || !c.body || !rewrite(c.body)) {
                    return false;
                }
            }
            return true;
        }
        if (auto* let = std::get_if<Let>(&e->node)) {
            if (!let->value || !let->body) {
                return false;
            }
            if (isHandedOn(*let->body, let->name)) {
                return handOn(e);
            }
            return rewrite(let->value) && rewrite(let->body);
        }
        if (auto* seq = std::get_if<Seq>(&e->node)) {
            for (auto& x : seq->exprs) {
                if (!x || !rewrite(x)) {
                    return false;
                }
            }
            return true;
        }
        return !uses(*e);
    }

    auto uses(const Expr& e) const -> bool {
        return readsVar(e, m_param) || callsTo(e, m_fn) != 0;
    }

    auto tupleOf(const ExprPtr& e) const -> const MakeTuple* {
        const auto* tuple = e ? std::get_if<MakeTuple>(&e->node) : nullptr;
        if (!tuple || tuple->elements.size() != m_size) {
            return nullptr;
        }
        for (const auto& x : tuple->elements) {
            if (!isAtomic(x)) {
                return nullptr;
            }
        }
        return tuple;
    }

    static auto cloned(const MakeTuple& tuple) -> std::vector<ExprPtr> {
        std::vector<ExprPtr> out;
        for (const auto& x : tuple.elements) {
            out.push_back(cloneExpr(*x));
        }
        return out;
    }

    // Whether `e` hands `name` to a recursion as the state.
    auto isHandedOn(const Expr& e, const std::string& name) const -> bool {
        if (const auto* call = isCallOf(e, m_fn)) {
            return isVar(call->args[m_index], name);
        }
        return anyChild(e, [&](const ExprPtr& c) { return isHandedOn(*c, name); });
    }

    // `let t = V in B`, B handing `t` to a recursion: B at the end of each of
    // V's branches, with the tuple that branch makes. B is code to repeat, so
    // where V has several branches it may only be the recursion.
    auto handOn(ExprPtr& e) -> bool {
        auto& let = std::get<Let>(e->node);
        std::size_t branches = 0;
        if (!endsInTuples(*let.value, branches)) {
            return false;
        }
        if (branches > 1 && !isCallOf(*let.body, m_fn)) {
            return false;
        }
        const auto name = let.name;
        const auto body = std::move(let.body);
        auto value = std::move(let.value);
        std::function<bool(ExprPtr&)> finish = [&](ExprPtr& x) -> bool {
            if (auto* inner = std::get_if<Let>(&x->node)) {
                return rewrite(inner->value) && finish(inner->body);
            }
            if (auto* match = std::get_if<Match>(&x->node)) {
                // The state taken apart: its elements are at hand.
                if (const auto* patterns = elementsOf(*match, m_param);
                    patterns && patterns->size() == m_size) {
                    auto inside = std::move(match->clauses.front().body);
                    for (std::size_t k = m_size; k-- > 0;) {
                        const auto& p = *(*patterns)[k];
                        if (p.kind == PatKind::Var) {
                            inside =
                                exprOf(Let{p.name, var(element(k)), std::move(inside), p.proven});
                        }
                    }
                    x = std::move(inside);
                    return finish(x);
                }
                for (const auto& s : match->subjects) {
                    if (!s || uses(*s)) {
                        return false;
                    }
                }
                for (auto& c : match->clauses) {
                    if ((c.guard && *c.guard && uses(**c.guard)) || !finish(c.body)) {
                        return false;
                    }
                }
                return true;
            }
            if (isMismatch(*x)) {
                return !uses(*x);
            }
            // The state as it was, or a new one.
            if (!isVar(x, m_param) && !tupleOf(x)) {
                return false;
            }
            const auto elements = isVar(x, m_param) ? ownElements() : cloned(*tupleOf(x));
            auto rest = cloneExpr(*body);
            if (!give(*rest, name, elements) || readsVar(*rest, name)) {
                return false;
            }
            x = std::move(rest);
            return rewriteRest(x);
        };
        if (!finish(value)) {
            return false;
        }
        e = std::move(value);
        return true;
    }

    // Every recursion in `e` that is handed `name`, called with `elements`.
    auto give(Expr& e, const std::string& name, const std::vector<ExprPtr>& elements) const
        -> bool {
        bool given = false;
        if (const auto* call = isCallOf(e, m_fn); call && isVar(call->args[m_index], name)) {
            redirect(std::get<Call>(e.node), elements);
            return true;
        }
        forEachChild(e, [&](ExprPtr& c) { given = (c && give(*c, name, elements)) || given; });
        return given;
    }

    // What followed the state: its recursion is redirected already.
    auto rewriteRest(ExprPtr& e) -> bool {
        return uses(*e) ? rewrite(e) : true;
    }

    // Whether each end of `e` is a tuple of the size, the state itself, or a
    // failure; how many are not failures.
    auto endsInTuples(const Expr& e, std::size_t& branches) const -> bool {
        if (const auto* let = std::get_if<Let>(&e.node)) {
            return let->body && endsInTuples(*let->body, branches);
        }
        if (const auto* match = std::get_if<Match>(&e.node)) {
            if (const auto* patterns = elementsOf(*match, m_param);
                patterns && patterns->size() == m_size) {
                return endsInTuples(*match->clauses.front().body, branches);
            }
            for (const auto& c : match->clauses) {
                if (!c.body || !endsInTuples(*c.body, branches)) {
                    return false;
                }
            }
            return true;
        }
        if (isMismatch(e)) {
            return true;
        }
        ++branches;
        if (const auto* v = std::get_if<Var>(&e.node)) {
            return v->name == m_param;
        }
        const auto* tuple = std::get_if<MakeTuple>(&e.node);
        if (!tuple || tuple->elements.size() != m_size) {
            return false;
        }
        for (const auto& x : tuple->elements) {
            if (!isAtomic(x)) {
                return false;
            }
        }
        return true;
    }

    const FunDef& m_fn;
    std::size_t m_index;
    std::size_t m_size;
    std::string m_name;
    std::string m_param;
};

// The tuples a function has made, by the name each is bound to.
using Tuples = std::map<std::string, std::vector<ExprPtr>>;

class Unpacker {
public:
    explicit Unpacker(Module& mod) : m_mod(mod) {}

    auto run() -> void {
        for (const auto& fn : m_mod.functions) {
            m_names.insert(fn.name);
        }
        for (int round = 0; round < kMaxRounds && once(); ++round) {}
    }

private:
    auto once() -> bool {
        std::vector<FunDef> made;
        std::set<std::size_t> replaced;
        for (std::size_t f = 0; f < m_mod.functions.size(); ++f) {
            const auto& fn = m_mod.functions[f];
            if (!isLoop(fn)) {
                continue;
            }
            const auto& clause = fn.clauses.front();
            for (std::size_t i = 0; i < clause.params.size(); ++i) {
                const auto size = tupleSize(*clause.body, clause.params[i]->name);
                if (size == 0) {
                    continue;
                }
                auto name = fn.name + "__unpacked";
                while (m_names.contains(name)) {
                    name += "_";
                }
                Unpacking unpacking(fn, i, size, name);
                auto copy = unpacking.make();
                if (!copy || !redirectCallers(f, i, size, unpacking)) {
                    continue;
                }
                m_names.insert(name);
                made.push_back(std::move(*copy));
                if (!isCalled(f)) {
                    replaced.insert(f);
                }
                break;
            }
        }
        std::vector<FunDef> kept;
        for (std::size_t f = 0; f < m_mod.functions.size(); ++f) {
            if (!replaced.contains(f)) {
                kept.push_back(std::move(m_mod.functions[f]));
            }
        }
        const bool changed = !made.empty();
        for (auto& fn : made) {
            kept.push_back(std::move(fn));
        }
        m_mod.functions = std::move(kept);
        return changed;
    }

    static auto isLoop(const FunDef& fn) -> bool {
        if (fn.exported || fn.clauses.size() != 1) {
            return false;
        }
        const auto& clause = fn.clauses.front();
        if ((clause.guard && *clause.guard) || (clause.test && *clause.test) || !clause.body) {
            return false;
        }
        for (const auto& p : clause.params) {
            if (!p || p->kind != PatKind::Var || !p->alias.empty()) {
                return false;
            }
        }
        return callsTo(*clause.body, fn) != 0;
    }

    // Whether a function other than itself still calls the one at `f`.
    auto isCalled(std::size_t f) const -> bool {
        for (std::size_t g = 0; g < m_mod.functions.size(); ++g) {
            for (const auto& clause : m_mod.functions[g].clauses) {
                if (g != f && clause.body && callsTo(*clause.body, m_mod.functions[f]) != 0) {
                    return true;
                }
            }
        }
        return false;
    }

    // Every call of the function at `f` whose tuple was made in sight.
    auto redirectCallers(std::size_t f, std::size_t index, std::size_t size, const Unpacking& to)
        -> bool {
        bool any = false;
        const auto& fn = m_mod.functions[f];
        for (std::size_t g = 0; g < m_mod.functions.size(); ++g) {
            for (auto& clause : m_mod.functions[g].clauses) {
                if (g != f && clause.body && callsTo(*clause.body, fn) != 0) {
                    Tuples tuples;
                    redirectIn(*clause.body, fn, index, size, to, tuples, any);
                }
            }
        }
        return any;
    }

    static auto redirectIn(
        Expr& e,
        const FunDef& fn,
        std::size_t index,
        std::size_t size,
        const Unpacking& to,
        Tuples& tuples,
        bool& any) -> void {
        if (const auto* let = std::get_if<Let>(&e.node); let && let->value) {
            if (const auto* tuple = std::get_if<MakeTuple>(&let->value->node);
                tuple && tuple->elements.size() == size) {
                std::vector<ExprPtr> elements;
                for (const auto& x : tuple->elements) {
                    if (!isAtomic(x)) {
                        elements.clear();
                        break;
                    }
                    elements.push_back(cloneExpr(*x));
                }
                if (!elements.empty()) {
                    tuples[let->name] = std::move(elements);
                }
            }
        }
        if (isCallOf(e, fn)) {
            auto& call = std::get<Call>(e.node);
            const auto* state = std::get_if<Var>(&call.args[index]->node);
            const auto found = state ? tuples.find(state->name) : tuples.end();
            if (found != tuples.end()) {
                to.redirect(call, found->second);
                any = true;
            }
            return;
        }
        forEachChild(e, [&](ExprPtr& c) {
            if (c) {
                redirectIn(*c, fn, index, size, to, tuples, any);
            }
        });
    }

    Module& m_mod;
    std::set<std::string> m_names;
};

} // namespace

auto unpackState(Module& mod) -> void {
    Unpacker(mod).run();
}

} // namespace kex::ir
