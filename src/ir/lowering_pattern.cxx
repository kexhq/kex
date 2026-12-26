// Patterns methods of Lowering, out of line (see lowering.hxx).
#include "lowering.hxx"
#include "clone.hxx"
#include "../common/stack_guard.hxx"

#include <algorithm>

namespace kex::ir {

auto Lowering::wildPat() -> PatternPtr {
    auto w = std::make_unique<Pattern>();
    w->kind = PatKind::Wild;
    return w;
}

// A match written in source: its `when` guards and its no-clause failure are
// the `guards` pass's to expand (passes/guards.cxx), which also names where
// the match was for that failure.
auto Lowering::sourceMatch(std::vector<ExprPtr> subjects, std::vector<MatchClause> clauses)
    -> ExprPtr {
    Match match;
    match.subjects = std::move(subjects);
    match.clauses = std::move(clauses);
    match.guards = GuardExpansion::Source;
    match.unmatchedAt = faultPrefix();
    auto e = std::make_unique<Expr>();
    e->node = std::move(match);
    return e;
}

auto Lowering::expandRescueGuards(std::vector<MatchClause> clauses) -> std::vector<MatchClause> {
    bool anyGuard = false;
    for (const auto& c : clauses) {
        if (c.guard) {
            anyGuard = true;
            break;
        }
    }
    if (!anyGuard) {
        return clauses;
    }
    const auto errName = fresh("Rescued");
    Match arms;
    arms.subjects.push_back(var(errName));
    arms.clauses = std::move(clauses);
    arms.guards = GuardExpansion::Rescue;
    MatchClause outer;
    auto bound = std::make_unique<Pattern>();
    bound->kind = PatKind::Var;
    bound->name = errName;
    outer.patterns.push_back(std::move(bound));
    outer.body = std::make_unique<Expr>();
    outer.body->node = std::move(arms);
    std::vector<MatchClause> out;
    out.push_back(std::move(outer));
    return out;
}

// Record-destructure `{ f, g: alias, h: { nested } }` → a flat list of
// (name, accessor-expr) bindings read by field name from `baseVar`.
// Recurses into nested record patterns.
// Read field `fname` from `base`. Prefer a direct element(pos, base) from
// the record layout — the accessor FUNCTION may be suppressed by a
// same-named user method (e.g. records.kex's `city` field vs `city`
// method), so calling `apply 'fname'/1` could hit the wrong function.
auto Lowering::fieldAccess(const std::string& fname, ExprPtr base) -> ExprPtr {
    auto it = fieldAccessors.find(fname);
    if (it != fieldAccessors.end() && !it->second.empty()) {
        return callE("erlang", "element", 2, two(litInt(it->second[0].position), std::move(base)));
    }
    return callE("", fname, 1, one(std::move(base)));
}

// Field read when the record's type IS known — a named pattern `Foo { x }`.
// Resolving by field name alone (fieldAccess above) takes the FIRST record
// in the program declaring that name, which for common names like `value`
// or `rest` is the prelude's 5-field ParseError. That yields silently wrong
// tuple offsets for the user's own record. With a type name in hand, index
// its declared layout directly.
auto Lowering::fieldAccessIn(const std::string& typeName, const std::string& fname, ExprPtr base)
    -> ExprPtr {
    if (!typeName.empty()) {
        if (auto rec = records.find(typeName); rec != records.end()) {
            const auto& fs = rec->second.fields;
            for (size_t i = 0; i < fs.size(); i++) {
                if (fs[i] == fname) {
                    return callE(
                        "erlang", "element", 2,
                        two(litInt(static_cast<int>(i) + 2), std::move(base)));
                }
            }
        }
    }
    return fieldAccess(fname, std::move(base));
}

auto Lowering::bindsOnlyNames(const ast::RecordPattern& pattern) -> bool {
    return std::all_of(
        pattern.fields.begin(), pattern.fields.end(), [](const ast::FieldPattern& field) {
            if (!field.pattern || std::holds_alternative<ast::VarPattern>((*field.pattern)->kind)) {
                return true;
            }
            const auto* nested = std::get_if<ast::RecordPattern>(&(*field.pattern)->kind);
            return nested && bindsOnlyNames(*nested);
        });
}

void Lowering::destructureRecordPattern(
    const std::string& baseVar,
    const ast::RecordPattern& rp,
    std::vector<std::pair<std::string, ExprPtr>>& prefix) {
    for (const auto& field : rp.fields) {
        auto acc = fieldAccessIn(hir->recordOfPattern(rp), field.name, var(baseVar));
        if (!field.pattern) {
            prefix.push_back({field.name, std::move(acc)});
        } else if (auto* vp = std::get_if<ast::VarPattern>(&(*field.pattern)->kind)) {
            prefix.push_back({vp->name, std::move(acc)});
        } else if (auto* nrp = std::get_if<ast::RecordPattern>(&(*field.pattern)->kind)) {
            std::string sub = fresh("rec");
            prefix.push_back({sub, std::move(acc)});
            destructureRecordPattern(sub, *nrp, prefix);
        } else {
            throw LowerError(diag::Code::UnsupportedRecordFieldSubPattern);
        }
    }
}

// Function-head record patterns also need to preserve non-variable field
// constraints (`{ x: 0.0 }`, tuple/list patterns). Register the variables
// before lowering the clause body, then wrap that body in field reads and
// Core Erlang matches so the constraint is enforced at call time.
void Lowering::collectRecordBindings(
    const ast::RecordPattern& rp, std::vector<std::string>& names) {
    for (const auto& field : rp.fields) {
        if (!field.pattern) {
            names.push_back(field.name);
        } else if (auto* vp = std::get_if<ast::VarPattern>(&(*field.pattern)->kind)) {
            names.push_back(vp->name);
        } else if (auto* nested = std::get_if<ast::RecordPattern>(&(*field.pattern)->kind)) {
            collectRecordBindings(*nested, names);
        }
    }
}

auto Lowering::wrapRecordPattern(
    const std::string& baseVar, const ast::RecordPattern& rp, ExprPtr body) -> ExprPtr {
    for (auto it = rp.fields.rbegin(); it != rp.fields.rend(); ++it) {
        auto value = fieldAccessIn(hir->recordOfPattern(rp), it->name, var(baseVar));
        if (!it->pattern) {
            body = makeLet(it->name, std::move(value), std::move(body));
        } else if (auto* vp = std::get_if<ast::VarPattern>(&(*it->pattern)->kind)) {
            body = makeLet(vp->name, std::move(value), std::move(body));
        } else if (auto* nested = std::get_if<ast::RecordPattern>(&(*it->pattern)->kind)) {
            std::string sub = fresh("rec");
            body = wrapRecordPattern(sub, *nested, std::move(body));
            body = makeLet(sub, std::move(value), std::move(body));
        } else {
            auto pattern = lowerPattern(*it->pattern);
            auto test = withTypeGuards(nullptr);
            body =
                makeMatch1(std::move(value), std::move(pattern), std::move(body), std::move(test));
        }
    }
    return body;
}

namespace {

// The pattern as a test only: what it would bind is not wanted, and the body
// binds those names again (wrapRecordPattern).
auto forgetBindings(Pattern& p) -> void {
    if (p.kind == PatKind::Var) {
        p.kind = PatKind::Wild;
        p.name.clear();
    }
    p.alias.clear();
    for (auto& arg : p.args) {
        if (arg) {
            forgetBindings(*arg);
        }
    }
    if (p.rest) {
        forgetBindings(*p.rest);
    }
}

} // namespace

// Whether the record in `base` has what `rp`'s fields ask for: a literal, a
// tuple or a constructor in a field (`Hero { level: 1 }`). Null when every
// field only binds a name. A function head tests this in its guard, so a
// record that does not match goes on to the next clause, where checking it
// in the body raised a mismatch (kexhq/kex#883).
auto Lowering::recordFieldTest(const ast::RecordPattern& rp, const Expr& base) -> ExprPtr {
    ExprPtr test;
    const auto conjoin = [&](ExprPtr more) {
        test = test ? intrin(Op::And, two(std::move(test), std::move(more))) : std::move(more);
    };
    for (const auto& field : rp.fields) {
        if (!field.pattern || std::holds_alternative<ast::VarPattern>((*field.pattern)->kind) ||
            std::holds_alternative<ast::WildcardPattern>((*field.pattern)->kind)) {
            continue;
        }
        auto value = fieldAccessIn(hir->recordOfPattern(rp), field.name, cloneExpr(base));
        if (auto* nested = std::get_if<ast::RecordPattern>(&(*field.pattern)->kind)) {
            if (auto inner = recordFieldTest(*nested, *value)) {
                conjoin(std::move(inner));
            }
            continue;
        }
        auto pattern = lowerPattern(*field.pattern);
        forgetBindings(*pattern);
        Match m;
        m.subjects.push_back(std::move(value));
        MatchClause matched;
        matched.patterns.push_back(std::move(pattern));
        matched.body = litBool(true);
        m.clauses.push_back(std::move(matched));
        MatchClause other;
        auto any = std::make_unique<Pattern>();
        any->kind = PatKind::Wild;
        other.patterns.push_back(std::move(any));
        other.body = litBool(false);
        m.clauses.push_back(std::move(other));
        auto e = std::make_unique<Expr>();
        e->node = std::move(m);
        conjoin(std::move(e));
    }
    return test;
}

// The anonymous `{ a, b }` pattern is STRUCTURAL: it matches any record
// carrying those fields, asserting no type. A record is a tagged tuple
// here, so there is no single Core Erlang pattern for that — but the set
// of record layouts is known at compile time, so the test is "the subject
// is a tuple tagged with one of the records that has every listed field".
// The fields themselves are then read through the generic accessors, which
// already dispatch on the tag.
//
// Deliberately tuple-only: a MAP does not match, matching the walker,
// whose `match` arm inspects RecordValue alone (`let { k } = map` is a
// different path and does destructure maps — see
// spec/record_pattern_anonymous.kex).
auto Lowering::anonymousRecordCandidates(const ast::RecordPattern& rp) -> std::vector<std::string> {
    std::vector<std::string> names;
    collectRecordBindings(rp, names);
    std::vector<std::string> tags;
    for (const auto& [record, info] : records) {
        const bool hasAll = std::all_of(rp.fields.begin(), rp.fields.end(), [&](const auto& field) {
            return std::find(info.fields.begin(), info.fields.end(), field.name) !=
                   info.fields.end();
        });
        if (hasAll) {
            tags.push_back(record);
        }
    }
    std::sort(tags.begin(), tags.end()); // stable output across runs
    return tags;
}

auto Lowering::anonymousRecordTest(const std::string& subject, const ast::RecordPattern& rp)
    -> ExprPtr {
    auto tags = anonymousRecordCandidates(rp);
    if (tags.empty()) {
        return litBool(false);
    }
    Match m;
    m.subjects.push_back(callE("erlang", "element", 2, two(litInt(1), var(subject))));
    for (const auto& tag : tags) {
        MatchClause hit;
        auto pat = atomPattern(tag);
        hit.patterns.push_back(std::move(pat));
        hit.body = litBool(true);
        m.clauses.push_back(std::move(hit));
    }
    MatchClause miss;
    miss.patterns.push_back(wildPat());
    miss.body = litBool(false);
    m.clauses.push_back(std::move(miss));
    auto tagTest = std::make_unique<Expr>();
    tagTest->node = std::move(m);
    // `element/1` would raise on a non-tuple, or on `()`, so the tuple tests
    // have to guard it rather than sit beside it in a conjunction.
    auto hasTag = matchBool(
        intrin(Op::Gt, two(callE("erlang", "tuple_size", 1, one(var(subject))), litInt(0))),
        std::move(tagTest), litBool(false));
    return matchBool(
        callE("erlang", "is_tuple", 1, one(var(subject))), std::move(hasTag), litBool(false));
}

// Read `field` off a subject known to be one of `tags`. The by-name
// accessor cannot be used here: it resolves to the FIRST record declaring
// the name (`value` is the prelude ParseError's fourth field), which is a
// silently wrong offset for anyone else's record. The candidate set is
// known, so dispatch on the tag and index each layout directly.
auto Lowering::anonymousFieldRead(
    const std::string& subject, const std::vector<std::string>& tags, const std::string& field)
    -> ExprPtr {
    Match m;
    m.subjects.push_back(callE("erlang", "element", 2, two(litInt(1), var(subject))));
    for (const auto& tag : tags) {
        const auto& fields = records.at(tag).fields;
        auto at = std::find(fields.begin(), fields.end(), field);
        if (at == fields.end()) {
            continue;
        }
        MatchClause hit;
        auto pat = atomPattern(tag);
        hit.patterns.push_back(std::move(pat));
        hit.body = callE(
            "erlang", "element", 2,
            two(litInt(static_cast<int>(at - fields.begin()) + 2), var(subject)));
        m.clauses.push_back(std::move(hit));
    }
    // With no record declaring `field` the case had no clauses at all,
    // which erlc rejects as a syntax error, so a top-level
    // `let { k } = { k: 1 }` failed to compile.
    MatchClause miss;
    auto wild = std::make_unique<Pattern>();
    wild->kind = PatKind::Wild;
    miss.patterns.push_back(std::move(wild));
    miss.body = runtimeError("pattern mismatch");
    m.clauses.push_back(std::move(miss));
    auto byTag = std::make_unique<Expr>();
    byTag->node = std::move(m);
    // A `let { k } = someMap` destructures a map too (the walker's
    // let-binding path does). Match arms never reach this on a map — the
    // structural test above admits tuples only. The key is `"k"`, or `:k`
    // in an atom-keyed map such as `{ k: 1 }` — the string key first, as
    // in the walker — and a missing one is its "pattern mismatch", not
    // an Erlang badkey.
    auto byAtom = matchBool(
        callE("maps", "is_key", 2, two(lit(LitKind::Atom, field), var(subject))),
        callE("maps", "get", 2, two(lit(LitKind::Atom, field), var(subject))),
        runtimeError("pattern mismatch"));
    auto byKey = matchBool(
        callE("maps", "is_key", 2, two(lit(LitKind::String, field), var(subject))),
        callE("maps", "get", 2, two(lit(LitKind::String, field), var(subject))), std::move(byAtom));
    return matchBool(
        callE("erlang", "is_map", 1, one(var(subject))), std::move(byKey), std::move(byTag));
}

auto Lowering::wrapAnonymousRecordPattern(
    const std::string& subject,
    const ast::RecordPattern& rp,
    ExprPtr body,
    const std::function<ExprPtr()>& onMiss) -> ExprPtr {
    auto tags = anonymousRecordCandidates(rp);
    for (auto it = rp.fields.rbegin(); it != rp.fields.rend(); ++it) {
        auto value = anonymousFieldRead(subject, tags, it->name);
        if (!it->pattern) {
            body = makeLet(it->name, std::move(value), std::move(body));
        } else if (auto* vp = std::get_if<ast::VarPattern>(&(*it->pattern)->kind)) {
            body = makeLet(vp->name, std::move(value), std::move(body));
        } else if (auto* nested = std::get_if<ast::RecordPattern>(&(*it->pattern)->kind);
                   nested && nested->typeName.empty()) {
            std::string sub = fresh("Anon");
            body = wrapAnonymousRecordPattern(sub, *nested, std::move(body), onMiss);
            body = makeLet(sub, std::move(value), std::move(body));
        } else if (onMiss) {
            Match m;
            m.subjects.push_back(std::move(value));
            MatchClause hit;
            hit.patterns.push_back(lowerPattern(*it->pattern));
            hit.body = std::move(body);
            m.clauses.push_back(std::move(hit));
            MatchClause miss;
            miss.patterns.push_back(wildPat());
            miss.body = onMiss();
            m.clauses.push_back(std::move(miss));
            body = std::make_unique<Expr>();
            body->node = std::move(m);
        } else {
            auto pattern = lowerPattern(*it->pattern);
            auto test = withTypeGuards(nullptr);
            body =
                makeMatch1(std::move(value), std::move(pattern), std::move(body), std::move(test));
        }
    }
    return body;
}

auto Lowering::anonymousRecordCanMiss(const ast::RecordPattern& rp) -> bool {
    return std::any_of(rp.fields.begin(), rp.fields.end(), [](const auto& field) {
        if (!field.pattern || std::holds_alternative<ast::VarPattern>((*field.pattern)->kind)) {
            return false;
        }
        if (auto* nested = std::get_if<ast::RecordPattern>(&(*field.pattern)->kind);
            nested && nested->typeName.empty()) {
            return anonymousRecordCanMiss(*nested);
        }
        return true;
    });
}

// The anonymous record pattern of a single-pattern clause, or null.
auto Lowering::anonymousRecordPattern(const std::vector<ast::PatternPtr>& pats)
    -> const ast::RecordPattern* {
    if (pats.size() != 1 || !pats[0]) {
        return nullptr;
    }
    auto* rp = std::get_if<ast::RecordPattern>(&pats[0]->kind);
    return rp && rp->typeName.empty() ? rp : nullptr;
}

// A top-level destructuring `let` has to expose every name it binds as its
// own 0-arity function, the same shape a simple `let name = value` gets.
// Each one re-runs the right-hand side and keeps its own component, which
// is already how top-level constants behave.
auto Lowering::topLevelPatternBinding(const ast::LetExpr& le, const std::string& name) -> ExprPtr {
    if (auto* rp = std::get_if<ast::RecordPattern>(&le.pattern->kind);
        rp && (rp->typeName.empty() || bindsOnlyNames(*rp))) {
        if (rp->typeName.empty()) {
            std::string rv = fresh("Anon");
            std::vector<std::string> names;
            collectRecordBindings(*rp, names);
            for (const auto& bound : names) {
                subst[bound] = bound;
            }
            return makeLet(rv, lower(le.value), wrapAnonymousRecordPattern(rv, *rp, var(name)));
        }
        std::string rv = fresh("rec");
        std::vector<std::pair<std::string, ExprPtr>> prefix;
        destructureRecordPattern(rv, *rp, prefix);
        for (auto& [nm, _] : prefix) {
            subst[nm] = nm;
        }
        ExprPtr body = var(name);
        for (auto it = prefix.rbegin(); it != prefix.rend(); ++it) {
            body = makeLet(it->first, std::move(it->second), std::move(body));
        }
        return makeLet(rv, lower(le.value), std::move(body));
    }
    auto val = lower(le.value);
    auto pat = lowerPattern(le.pattern);
    auto test = withTypeGuards(nullptr);
    return makeMatch1(std::move(val), std::move(pat), var(name), std::move(test));
}

// Combines them with whatever guard the clause already had. Always call
// it where a clause is built, even when it has no `when`: leaving a test
// behind would silently make the alternative match everything.
auto Lowering::withTypeGuards(ExprPtr existing) -> std::optional<ExprPtr> {
    ExprPtr tests;
    for (auto& test : pendingTypeGuards) {
        tests = tests ? callE("erlang", "and", 2, two(std::move(tests), std::move(test)))
                      : std::move(test);
    }
    pendingTypeGuards.clear();
    if (!tests) {
        if (!existing) {
            return std::nullopt;
        }
        return std::optional<ExprPtr>{std::move(existing)};
    }
    if (!existing) {
        return std::optional<ExprPtr>{std::move(tests)};
    }
    // Type tests first, SHORT-CIRCUITED: the `when` guard may hold a
    // partial operation (a checked `kex_intrinsic_number` comparison raises
    // on mistyped values), so the old `and(guard, tests)` — strict, guard
    // first — was fatal where the walker, which type-tests first and skips
    // the guard, falls through (risk #8). The tests themselves are total
    // BIFs (`typeGuard`'s one partial shape short-circuits internally), so
    // conjoining them is safe; only the guard needs the nested case.
    // Safe in every consumer: match paths move the guard out of native
    // position (the `guards` pass), rescue drops it at emission, and
    // receive rejects type patterns outright.
    Match m;
    m.subjects.push_back(std::move(tests));
    MatchClause pass;
    auto tp = std::make_unique<Pattern>();
    tp->kind = PatKind::Lit;
    tp->litKind = LitKind::Bool;
    tp->litBool = true;
    pass.patterns.push_back(std::move(tp));
    pass.body = std::move(existing);
    MatchClause fail;
    fail.patterns.push_back(wildPat());
    fail.body = litBool(false);
    m.clauses.push_back(std::move(pass));
    m.clauses.push_back(std::move(fail));
    auto e = std::make_unique<Expr>();
    e->node = std::move(m);
    return std::optional<ExprPtr>{std::move(e)};
}

auto Lowering::lowerPattern(const ast::PatternPtr& p) -> PatternPtr {
    if (kex::stack::nearEnd()) {
        throw LowerError(diag::Code::NestedTooDeepToCompile);
    }
    if (!p) {
        auto w = std::make_unique<Pattern>();
        w->kind = PatKind::Wild;
        return w;
    }
    return std::visit(
        [&](const auto& pn) -> PatternPtr {
            using T = std::decay_t<decltype(pn)>;
            auto out = std::make_unique<Pattern>();
            if constexpr (std::is_same_v<T, ast::WildcardPattern>) {
                out->kind = PatKind::Wild;
            } else if constexpr (std::is_same_v<T, ast::VarPattern>) {
                out->kind = PatKind::Var;
                out->name = pn.name;
                out->proven = provenOf(hir ? hir->boundTypeOf(*p) : nullptr);
                subst[pn.name] = pn.name; // pattern vars are binding sites
            } else if constexpr (std::is_same_v<T, ast::TypePattern>) {
                // `s : String =>` binds like a variable and tests like a
                // guard. The test is left in pendingTypeGuards for the clause
                // being built to pick up — a pattern alone cannot carry one.
                const auto name =
                    pn.name.empty() || names::isWildcard(pn.name) ? fresh("Typed") : pn.name;
                out->kind = PatKind::Var;
                out->name = name;
                subst[name] = name;
                // One the checker proved takes every value of its form asks
                // only the form (TypeChecker::formOnlyTypePatterns).
                const bool formOnly = hir && hir->testsFormOnly(*p);
                pendingTypeGuards.push_back(
                    !pn.type   ? litBool(true)
                    : formOnly ? typeGuard(guardTypeOf(*pn.type), var(name))
                               : typePatternTest(*pn.type, name));
            } else if constexpr (std::is_same_v<T, ast::LiteralPattern>) {
                out->kind = PatKind::Lit;
                switch (pn.literal.type) {
                    case TokenType::Integer:
                        out->litKind = LitKind::Int;
                        out->litText = pn.literal.value;
                        break;
                    case TokenType::Float:
                        out->litKind = LitKind::Float;
                        out->litText = pn.literal.value;
                        break;
                    case TokenType::String:
                    case TokenType::RawString:
                        out->litKind = LitKind::String;
                        out->litText = pn.literal.value;
                        break;
                    case TokenType::Char:
                        out->litKind = LitKind::Char;
                        out->litText = pn.literal.value;
                        break;
                    case TokenType::True:
                        out->litKind = LitKind::Bool;
                        out->litBool = true;
                        break;
                    case TokenType::False:
                        out->litKind = LitKind::Bool;
                        out->litBool = false;
                        break;
                    case TokenType::Atom:
                        out->litKind = LitKind::Atom;
                        out->litText = pn.literal.value;
                        break;
                    default: throw LowerError(diag::Code::UnsupportedLiteralPattern);
                }
            } else if constexpr (std::is_same_v<T, ast::ConstructorPattern>) {
                if (pn.value && (pn.isExpanded || hir->matchesConstant(*p))) {
                    // Bound and compared as `==` compares: the test goes where
                    // a type pattern's does. A receive's guard can only
                    // compare, so it reads the constant before it waits.
                    const auto name = fresh("Matched");
                    out->kind = PatKind::Var;
                    out->name = name;
                    if (receiveConstants) {
                        const auto constant = fresh("Constant");
                        receiveConstants->push_back({constant, lower(pn.value)});
                        receiveTests.push_back(intrin(Op::Eq, two(var(name), var(constant))));
                    } else {
                        pendingTypeGuards.push_back(callE(
                            "kex_intrinsic_number", "eq", 2, two(var(name), lower(pn.value))));
                    }
                    return out;
                }
                out->kind = PatKind::Construct;
                out->tag = pn.name;
                for (const auto& a : pn.args) {
                    out->args.push_back(lowerPattern(a));
                }
            } else if constexpr (std::is_same_v<T, ast::TuplePattern>) {
                if (pn.elements.empty()) {
                    out->kind = PatKind::Lit;
                    out->litKind = LitKind::Atom;
                    out->litText = litUnitName;
                } else {
                    out->kind = PatKind::Tuple;
                    for (const auto& a : pn.elements) {
                        out->args.push_back(lowerPattern(a));
                    }
                }
            } else if constexpr (std::is_same_v<T, ast::ListPattern>) {
                out->kind = PatKind::List;
                out->ofString = hir->destructuresString(*p);
                for (const auto& a : pn.elements) {
                    out->args.push_back(lowerPattern(a));
                }
                if (pn.rest) {
                    out->rest = lowerPattern(*pn.rest);
                }
                // A binary segment holds a codepoint, and the tail the rest of the
                // binary: a character is bound or a Char literal, the tail bound
                // or a String literal.
                if (out->ofString) {
                    const auto isA = [](const PatternPtr& q, LitKind literal) {
                        return q->kind == PatKind::Var || q->kind == PatKind::Wild ||
                               (q->kind == PatKind::Lit && q->litKind == literal);
                    };
                    for (const auto& element : out->args) {
                        if (!isA(element, LitKind::Char)) {
                            throw LowerError(diag::Code::StringCharPatternNotChar);
                        }
                    }
                    if (out->rest && !isA(out->rest, LitKind::String)) {
                        throw LowerError(diag::Code::StringRestPatternNotString);
                    }
                }
            } else if constexpr (std::is_same_v<T, ast::ThisPattern>) {
                return pn.inner ? lowerPattern(pn.inner) : [&] {
                    auto w = std::make_unique<Pattern>();
                    w->kind = PatKind::Wild;
                    return w;
                }();
            } else if constexpr (std::is_same_v<T, ast::RecordPattern>) {
                // A record is a tagged tuple {'Name', f1, f2, ...} in
                // declaration order, so a NAMED pattern is just a constructor
                // pattern: wildcard every field the pattern doesn't mention.
                // That asserts the record's type structurally, which is exactly
                // what `Foo { x }` means — no extra guard required.
                if (pn.typeName.empty()) {
                    throw LowerError(
                        diag::Code::AnonymousRecordPattern,
                        {{"pattern", "{ ... }"}, {"example", "Foo { ... }"}});
                }
                const auto recordName = hir->recordOfPattern(pn);
                auto rec = records.find(recordName);
                if (rec == records.end()) {
                    throw LowerError(diag::Code::UnknownRecordInPattern, {{"name", pn.typeName}});
                }
                out->kind = PatKind::Construct;
                out->tag = recordName;
                for (const auto& fieldName : rec->second.fields) {
                    const ast::FieldPattern* bound = nullptr;
                    for (const auto& f : pn.fields) {
                        if (!f.isStringKey && f.name == fieldName) {
                            bound = &f;
                            break;
                        }
                    }
                    if (!bound) {
                        auto w = std::make_unique<Pattern>();
                        w->kind = PatKind::Wild;
                        out->args.push_back(std::move(w));
                    } else if (bound->pattern && *bound->pattern) {
                        out->args.push_back(lowerPattern(*bound->pattern));
                    } else {
                        // Shorthand `{ x }` binds the field to its own name.
                        auto v = std::make_unique<Pattern>();
                        v->kind = PatKind::Var;
                        v->name = bound->name;
                        subst[bound->name] = bound->name;
                        out->args.push_back(std::move(v));
                    }
                }
            } else {
                throw LowerError(diag::Code::UnsupportedPatternKind);
            }
            return out;
        },
        p->kind);
}

// A type pattern names the whole value: `items: [String]` does not match
// `["a", 1]`, whose list shape alone typeGuard accepts (kexhq/kex#1011). The
// shape is tested first, short-circuited, as the element test is no guard:
// the `guards` pass moves it out of guard position.
auto Lowering::typePatternTest(const ast::TypeExpr& type, const std::string& v) -> ExprPtr {
    // `String?` is None, or a Just holding a String. typeGuard has no form
    // for it, and tested for a value tagged 'String?', which none is: an
    // Optional type pattern matched nothing on the BEAM.
    if (const auto* optional = std::get_if<ast::OptionalType>(&type.kind)) {
        const auto item = fresh("Element");
        const auto clause = [](PatternPtr pattern, ExprPtr body) {
            MatchClause made;
            made.patterns.push_back(std::move(pattern));
            made.body = std::move(body);
            return made;
        };
        auto none = std::make_unique<Pattern>();
        none->kind = PatKind::Lit;
        none->litKind = LitKind::None;
        none->litText = "none";
        auto just = std::make_unique<Pattern>();
        just->kind = PatKind::Construct;
        just->tag = "Just";
        auto bound = std::make_unique<Pattern>();
        bound->kind = PatKind::Var;
        bound->name = item;
        just->args.push_back(std::move(bound));
        auto other = std::make_unique<Pattern>();
        other->kind = PatKind::Wild;
        Match m;
        m.subjects.push_back(var(v));
        m.clauses.push_back(clause(std::move(none), litBool(true)));
        m.clauses.push_back(clause(
            std::move(just),
            optional->inner ? typePatternTest(*optional->inner, item) : litBool(true)));
        m.clauses.push_back(clause(std::move(other), litBool(false)));
        auto e = std::make_unique<Expr>();
        e->node = std::move(m);
        return e;
    }
    auto shape = typeGuard(guardTypeOf(type), var(v));
    auto elements = elementTypeTest(type, v);
    if (!elements) {
        return shape;
    }
    return matchBool(std::move(shape), std::move(elements), litBool(false));
}

auto Lowering::elementTypeTest(const ast::TypeExpr& type, const std::string& v) -> ExprPtr {
    const auto passesAll = [](const ExprPtr& test) {
        const auto* literal = std::get_if<Lit>(&test->node);
        return literal && literal->kind == LitKind::Bool && literal->boolValue;
    };
    // Every member of `collection` is an `element`.
    const auto each = [&](const ast::TypeExprPtr& element, ExprPtr collection) -> ExprPtr {
        if (!element) {
            return nullptr;
        }
        const auto item = fresh("Element");
        auto test = typePatternTest(*element, item);
        if (passesAll(test)) {
            return nullptr;
        }
        Lambda lambda;
        lambda.params = {item};
        lambda.body = std::move(test);
        auto fun = std::make_unique<Expr>();
        fun->node = std::move(lambda);
        return callE("lists", "all", 2, two(std::move(fun), std::move(collection)));
    };
    const auto both = [&](ExprPtr first, ExprPtr second) -> ExprPtr {
        if (!first || !second) {
            return first ? std::move(first) : std::move(second);
        }
        return matchBool(std::move(first), std::move(second), litBool(false));
    };
    return std::visit(
        [&](const auto& node) -> ExprPtr {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, ast::ListType>) {
                return each(node.element, var(v));
            } else if constexpr (std::is_same_v<T, ast::MapType>) {
                return both(
                    each(node.key, callE("kex_intrinsic_map", "keys", 1, one(var(v)))),
                    each(node.value, callE("kex_intrinsic_map", "values", 1, one(var(v)))));
            } else if constexpr (std::is_same_v<T, ast::TupleType>) {
                ExprPtr test = callE(
                    "erlang", "=:=", 2,
                    two(callE("erlang", "tuple_size", 1, one(var(v))),
                        litInt(static_cast<long>(node.elements.size()))));
                for (size_t i = 0; i < node.elements.size(); ++i) {
                    if (!node.elements[i]) {
                        continue;
                    }
                    const auto item = fresh("Element");
                    auto check = typePatternTest(*node.elements[i], item);
                    if (passesAll(check)) {
                        continue;
                    }
                    test = both(
                        std::move(test), makeLet(
                                             item,
                                             callE(
                                                 "erlang", "element", 2,
                                                 two(litInt(static_cast<long>(i + 1)), var(v))),
                                             std::move(check)));
                }
                return test;
            } else {
                return nullptr;
            }
        },
        type.kind);
}

} // namespace kex::ir
