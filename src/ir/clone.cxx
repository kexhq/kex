#include "clone.hxx"

#include "walk.hxx"

#include <map>

namespace kex::ir {

namespace {

struct Cloner {
    const Rename& rename;
    // The `letrec` functions bound in the copied code so far: a local call
    // to one of them is renamed with it.
    std::set<std::string> localFunctions;

    auto renamed(const std::string& n) const -> std::string {
        return rename ? rename(n) : n;
    }

    auto pattern(const Pattern& p) const -> PatternPtr {
        auto out = std::make_unique<Pattern>();
        out->kind = p.kind;
        out->litKind = p.litKind;
        out->litText = p.litText;
        out->litBool = p.litBool;
        out->name = p.kind == PatKind::Var ? renamed(p.name) : p.name;
        out->tag = p.tag;
        for (const auto& a : p.args) {
            out->args.push_back(a ? pattern(*a) : nullptr);
        }
        if (p.rest) {
            out->rest = pattern(*p.rest);
        }
        out->ofString = p.ofString;
        out->ofBytes = p.ofBytes;
        out->alias = p.alias.empty() ? p.alias : renamed(p.alias);
        out->proven = p.proven;
        return out;
    }

    auto copyEach(const std::vector<ExprPtr>& es) -> std::vector<ExprPtr> {
        std::vector<ExprPtr> out;
        out.reserve(es.size());
        for (const auto& e : es) {
            out.push_back(maybe(e));
        }
        return out;
    }

    auto maybe(const ExprPtr& e) -> ExprPtr {
        return e ? expr(*e) : nullptr;
    }

    auto clauses(const std::vector<MatchClause>& cs) -> std::vector<MatchClause> {
        std::vector<MatchClause> out;
        for (const auto& c : cs) {
            MatchClause copy;
            for (const auto& p : c.patterns) {
                copy.patterns.push_back(p ? pattern(*p) : nullptr);
            }
            if (c.guard) {
                copy.guard = maybe(*c.guard);
            }
            copy.body = maybe(c.body);
            out.push_back(std::move(copy));
        }
        return out;
    }

    auto expr(const Expr& e) -> ExprPtr {
        auto out = std::make_unique<Expr>();
        std::visit(
            [&](const auto& n) {
                using T = std::decay_t<decltype(n)>;
                if constexpr (std::is_same_v<T, Lit>) {
                    out->node = n;
                } else if constexpr (std::is_same_v<T, Var>) {
                    out->node = Var{renamed(n.name)};
                } else if constexpr (std::is_same_v<T, Intrinsic>) {
                    out->node = Intrinsic{n.op,  copyEach(n.args), n.overflowSite, n.operands,
                                          n.raw, n.faultSite};
                } else if constexpr (std::is_same_v<T, Call>) {
                    const bool local = n.module.empty() && localFunctions.contains(n.name);
                    out->node = Call{n.module,  local ? renamed(n.name) : n.name,
                                     n.arity,   copyEach(n.args),
                                     n.tail,    n.faultSite,
                                     n.receiver};
                } else if constexpr (std::is_same_v<T, CallIndirect>) {
                    out->node =
                        CallIndirect{maybe(n.callee), copyEach(n.args), n.tail, n.faultSite};
                } else if constexpr (std::is_same_v<T, Let>) {
                    out->node = Let{renamed(n.name), maybe(n.value), maybe(n.body), n.proven};
                } else if constexpr (std::is_same_v<T, Seq>) {
                    out->node = Seq{copyEach(n.exprs)};
                } else if constexpr (std::is_same_v<T, Match>) {
                    out->node =
                        Match{copyEach(n.subjects), clauses(n.clauses), n.guards, n.unmatchedAt};
                } else if constexpr (std::is_same_v<T, Construct>) {
                    out->node = Construct{n.tag, copyEach(n.args)};
                } else if constexpr (std::is_same_v<T, MakeTuple>) {
                    out->node = MakeTuple{copyEach(n.elements)};
                } else if constexpr (std::is_same_v<T, MakeList>) {
                    out->node = MakeList{
                        copyEach(n.elements),
                        n.rest ? std::optional(maybe(*n.rest)) : std::nullopt};
                } else if constexpr (std::is_same_v<T, FieldGet>) {
                    out->node = FieldGet{maybe(n.record), n.position, n.fieldName, n.type};
                } else if constexpr (std::is_same_v<T, Convert>) {
                    out->node = Convert{maybe(n.value), n.from, n.to};
                } else if constexpr (std::is_same_v<T, Lambda>) {
                    std::vector<std::string> params;
                    for (const auto& p : n.params) {
                        params.push_back(renamed(p));
                    }
                    out->node = Lambda{
                        std::move(params), maybe(n.body), n.ownReturnScope, n.pure, n.proven};
                } else if constexpr (std::is_same_v<T, Return>) {
                    out->node = Return{maybe(n.value)};
                } else if constexpr (std::is_same_v<T, TryThrow>) {
                    out->node = TryThrow{maybe(n.error)};
                } else if constexpr (std::is_same_v<T, TryCatch>) {
                    out->node = TryCatch{maybe(n.body), clauses(n.clauses), n.tryOnly};
                } else if constexpr (std::is_same_v<T, LetRec>) {
                    const bool fresh = localFunctions.insert(n.name).second;
                    std::vector<std::string> params;
                    for (const auto& p : n.params) {
                        params.push_back(renamed(p));
                    }
                    out->node = LetRec{
                        renamed(n.name), std::move(params), maybe(n.funBody), maybe(n.contBody)};
                    if (fresh) {
                        localFunctions.erase(n.name);
                    }
                } else if constexpr (std::is_same_v<T, Receive>) {
                    Receive copy;
                    for (const auto& c : n.clauses) {
                        copy.clauses.push_back(
                            {c.pattern ? pattern(*c.pattern) : nullptr, maybe(c.body),
                             c.guard ? std::optional<ExprPtr>{maybe(*c.guard)} : std::nullopt});
                    }
                    if (n.senderVar) {
                        copy.senderVar = renamed(*n.senderVar);
                    }
                    if (n.timeout) {
                        copy.timeout = maybe(*n.timeout);
                    }
                    if (n.afterBody) {
                        copy.afterBody = maybe(*n.afterBody);
                    }
                    out->node = std::move(copy);
                }
            },
            e.node);
        return out;
    }
};

} // namespace

auto cloneExpr(const Expr& e, const Rename& rename) -> ExprPtr {
    Cloner cloner{rename, {}};
    return cloner.expr(e);
}

auto clonePattern(const Pattern& p, const Rename& rename) -> PatternPtr {
    Cloner cloner{rename, {}};
    return cloner.pattern(p);
}

auto bindPattern(const Pattern& p, std::set<std::string>& bound) -> void {
    if (p.kind == PatKind::Var) {
        bound.insert(p.name);
    }
    if (!p.alias.empty()) {
        bound.insert(p.alias);
    }
    for (const auto& a : p.args) {
        if (a) {
            bindPattern(*a, bound);
        }
    }
    if (p.rest) {
        bindPattern(*p.rest, bound);
    }
}

namespace {

// The names in scope as a walk goes down, each counted as often as it is bound
// on the way: a binding is taken back on the way up, rather than the set copied
// at every scope, which cost a long chain of lets time squared in its length.
class FreeNames {
public:
    FreeNames(std::set<std::string> bound, std::set<std::string>& out) : m_out(out) {
        for (auto& name : bound) {
            m_bound.emplace(name, 1);
        }
    }

    auto expr(const Expr& e) -> void {
        std::visit(
            [&](const auto& n) {
                using T = std::decay_t<decltype(n)>;
                if constexpr (std::is_same_v<T, Var>) {
                    if (!m_bound.contains(n.name)) {
                        m_out.insert(n.name);
                    }
                } else if constexpr (std::is_same_v<T, Let>) {
                    visit(n.value);
                    bind(n.name);
                    visit(n.body);
                    unbind(n.name);
                } else if constexpr (std::is_same_v<T, Match>) {
                    for (const auto& s : n.subjects) {
                        visit(s);
                    }
                    clauses(n.clauses);
                } else if constexpr (std::is_same_v<T, Lambda>) {
                    for (const auto& p : n.params) {
                        bind(p);
                    }
                    visit(n.body);
                    for (const auto& p : n.params) {
                        unbind(p);
                    }
                } else if constexpr (std::is_same_v<T, TryCatch>) {
                    visit(n.body);
                    clauses(n.clauses);
                } else if constexpr (std::is_same_v<T, LetRec>) {
                    for (const auto& p : n.params) {
                        bind(p);
                    }
                    visit(n.funBody);
                    for (const auto& p : n.params) {
                        unbind(p);
                    }
                    visit(n.contBody);
                } else if constexpr (std::is_same_v<T, Receive>) {
                    for (const auto& c : n.clauses) {
                        std::set<std::string> names;
                        if (n.senderVar) {
                            names.insert(*n.senderVar);
                        }
                        if (c.pattern) {
                            bindPattern(*c.pattern, names);
                        }
                        bindAll(names);
                        if (c.guard) {
                            visit(*c.guard);
                        }
                        visit(c.body);
                        unbindAll(names);
                    }
                    if (n.timeout) {
                        visit(*n.timeout);
                    }
                    if (n.afterBody) {
                        visit(*n.afterBody);
                    }
                } else {
                    forEachChild(e, [&](const ExprPtr& c) { visit(c); });
                }
            },
            e.node);
    }

private:
    auto visit(const ExprPtr& e) -> void {
        if (e) {
            expr(*e);
        }
    }

    auto clauses(const std::vector<MatchClause>& cs) -> void {
        for (const auto& c : cs) {
            std::set<std::string> names;
            for (const auto& p : c.patterns) {
                if (p) {
                    bindPattern(*p, names);
                }
            }
            bindAll(names);
            if (c.guard) {
                visit(*c.guard);
            }
            visit(c.body);
            unbindAll(names);
        }
    }

    auto bind(const std::string& name) -> void {
        m_bound[name]++;
    }

    auto unbind(const std::string& name) -> void {
        const auto it = m_bound.find(name);
        if (--it->second == 0) {
            m_bound.erase(it);
        }
    }

    auto bindAll(const std::set<std::string>& names) -> void {
        for (const auto& name : names) {
            bind(name);
        }
    }

    auto unbindAll(const std::set<std::string>& names) -> void {
        for (const auto& name : names) {
            unbind(name);
        }
    }

    std::map<std::string, int> m_bound;
    std::set<std::string>& m_out;
};

} // namespace

auto collectFree(const Expr& e, std::set<std::string> bound, std::set<std::string>& out) -> void {
    FreeNames(std::move(bound), out).expr(e);
}

auto returnsEarly(const Expr& e) -> bool {
    if (std::holds_alternative<Return>(e.node)) {
        return true;
    }
    if (const auto* lambda = std::get_if<Lambda>(&e.node); lambda && lambda->ownReturnScope) {
        return false;
    }
    return anyChild(e, [](const ExprPtr& c) { return returnsEarly(*c); });
}

} // namespace kex::ir
