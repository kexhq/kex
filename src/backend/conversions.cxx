#include "conversions.hxx"

#include "../ir/clone.hxx"
#include "emitting.hxx"

#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

namespace kex::backend {

namespace {

using ir::Expr;
using ir::ExprPtr;
using ir::Op;
using ir::PatKind;
using ir::Pattern;
using ir::Type;
using Kind = ir::Type::Kind;

const Type kAny;

auto expr(auto node) -> ExprPtr {
    auto out = std::make_unique<Expr>();
    out->node = std::move(node);
    return out;
}

// The type of what an expression answers; none for one that never does.
using Answer = std::optional<Type>;

auto joined(const Answer& a, const Answer& b) -> Answer {
    if (!a || !b) {
        return a ? a : b;
    }
    return *a == *b ? a : kAny;
}

// The intrinsics that only fail.
auto fails(const ir::Call& call) -> bool {
    return call.module == kIntrinsic &&
           (call.name == "fun.patternMismatch" || call.name == "value.error");
}

struct Signature {
    std::vector<Type> params;
    Type result;
};

auto signatureOf(const ir::FunDef& function) -> Signature {
    Signature out;
    for (int i = 0; i < function.arity; ++i) {
        Answer type;
        for (const auto& clause : function.clauses) {
            type = joined(type, clause.params[static_cast<std::size_t>(i)]->proven.type);
        }
        out.params.push_back(type.value_or(kAny));
    }
    Answer result;
    for (const auto& clause : function.clauses) {
        result = joined(result, clause.result);
    }
    out.result = result.value_or(kAny);
    return out;
}

class Converter {
public:
    explicit Converter(std::vector<ir::FunDef>& functions) : m_functions(functions) {
        for (const auto& function : functions) {
            m_signatures.emplace(std::pair{function.name, function.arity}, signatureOf(function));
        }
    }

    auto run() -> std::size_t {
        for (auto& function : m_functions) {
            const auto& signature = m_signatures.at({function.name, function.arity});
            m_result = signature.result;
            m_function = function.name;
            for (auto& clause : function.clauses) {
                if (const auto type =
                        way(clause.params, signature.params, clause.guard, clause.body)) {
                    convert(clause.body, *type, signature.result);
                }
                clause.result = signature.result;
            }
        }
        return m_changes;
    }

private:
    // The names bound in a part of the program, and what each is there.
    class Scope {
    public:
        explicit Scope(std::map<std::string, Type>& names) : m_names(names) {}
        Scope(const Scope&) = delete;
        auto operator=(const Scope&) -> Scope& = delete;
        ~Scope() {
            for (auto at = m_before.rbegin(); at != m_before.rend(); ++at) {
                if (at->second) {
                    m_names[at->first] = *at->second;
                } else {
                    m_names.erase(at->first);
                }
            }
        }
        auto bind(const std::string& name, const Type& type) -> void {
            const auto found = m_names.find(name);
            m_before.emplace_back(
                name, found == m_names.end() ? std::nullopt : std::optional{found->second});
            m_names[name] = type;
        }

    private:
        std::map<std::string, Type>& m_names;
        std::vector<std::pair<std::string, std::optional<Type>>> m_before;
    };

    // Names that arrive as Any and are known to be something.
    using Rebound = std::vector<std::pair<std::string, Type>>;

    // ── Converting ──────────────────────────────────────────────────────────

    auto wrap(ExprPtr& e, const Type& from, const Type& to) -> void {
        e = expr(ir::Convert{std::move(e), from, to});
        ++m_changes;
    }

    // `e`, which answers `from`, made to answer `to`: in each of its ways out,
    // so that a call in tail position is converted and nothing around it.
    auto convert(ExprPtr& e, const Type& from, const Type& to) -> void {
        if (from == to) {
            return;
        }
        if (auto* let = std::get_if<ir::Let>(&e->node)) {
            convert(let->body, from, to);
        } else if (auto* seq = std::get_if<ir::Seq>(&e->node)) {
            convert(seq->exprs.back(), from, to);
        } else if (auto* match = std::get_if<ir::Match>(&e->node)) {
            for (auto& clause : match->clauses) {
                convert(clause.body, from, to);
            }
        } else if (auto* caught = std::get_if<ir::TryCatch>(&e->node)) {
            convert(caught->body, from, to);
            for (auto& clause : caught->clauses) {
                convert(clause.body, from, to);
            }
        } else if (auto* local = std::get_if<ir::LetRec>(&e->node)) {
            const Bound bound(m_locals, *local, nullptr);
            convert(local->contBody, from, to);
        } else if (const auto* entered = localOf(*e)) {
            // Where its body answers, wherever that is entered: once.
            const auto answer = m_answers.find(entered->node);
            if (answer != m_answers.end() && answer->second != to) {
                answer->second = to;
                const Bound bound(m_locals, *entered->node, nullptr);
                convert(entered->node->funBody, from, to);
            }
        } else if (auto* done = std::get_if<ir::Convert>(&e->node); done && done->from == to) {
            // There and back.
            auto value = std::move(done->value);
            e = std::move(value);
            ++m_changes;
        } else if (!neverAnswers(*e)) {
            // The checker takes no value of one known type for another.
            if (from.known() && to.known()) {
                throw std::logic_error(
                    "a value in " + m_function + " has two types that do not agree");
            }
            wrap(e, from, to);
        }
    }

    static auto neverAnswers(const Expr& e) -> bool {
        if (const auto* call = std::get_if<ir::Call>(&e.node)) {
            return fails(*call);
        }
        return std::holds_alternative<ir::Return>(e.node) ||
               std::holds_alternative<ir::TryThrow>(e.node);
    }

    // Goes over `e` and has it answer `to`.
    auto coerce(ExprPtr& e, const Type& to) -> void {
        if (const auto type = visit(e)) {
            convert(e, *type, to);
        }
    }
    auto coerceAll(std::vector<ExprPtr>& parts, const Type& to) -> void {
        for (auto& part : parts) {
            coerce(part, to);
        }
    }

    // ── Local functions ─────────────────────────────────────────────────────

    // One in scope, and what is known of it while its body is gone over.
    struct Local {
        ir::LetRec* node;
        // The names bound around it.
        std::map<std::string, Type> names;
        // What it takes; none before it is entered.
        std::optional<std::vector<Type>> params;
        // What a round is given by the one before, while that is looked for.
        std::optional<std::vector<Answer>> given;
    };
    using Locals = std::map<std::pair<std::string, std::size_t>, Local*>;

    // `node` in scope, as `local` or, where only its place matters, as one of
    // its own.
    class Bound {
    public:
        Bound(Locals& locals, ir::LetRec& node, Local* local)
            : m_locals(locals), m_key(node.name, node.params.size()), m_own{&node, {}, {}, {}} {
            auto& slot = m_locals[m_key];
            m_outer = std::exchange(slot, local ? local : &m_own);
        }
        Bound(const Bound&) = delete;
        auto operator=(const Bound&) -> Bound& = delete;
        ~Bound() {
            m_locals[m_key] = m_outer;
        }

    private:
        Locals& m_locals;
        std::pair<std::string, std::size_t> m_key;
        Local m_own;
        Local* m_outer;
    };

    // The local function `e` calls, or null.
    auto localOf(const Expr& e) const -> Local* {
        const auto* call = std::get_if<ir::Call>(&e.node);
        return call ? localOf(*call) : nullptr;
    }
    auto localOf(const ir::Call& call) const -> Local* {
        if (!call.module.empty()) {
            return nullptr;
        }
        const auto found = m_locals.find({call.name, call.args.size()});
        return found == m_locals.end() ? nullptr : found->second;
    }

    // Goes over `body`, `local`'s or a copy of it, with its parameters bound.
    auto round(Local& local, ExprPtr& body) -> Answer {
        std::swap(m_names, local.names);
        Answer answer;
        {
            Scope scope(m_names);
            for (std::size_t i = 0; i < local.node->params.size(); ++i) {
                scope.bind(local.node->params[i], (*local.params)[i]);
            }
            answer = visit(body);
        }
        std::swap(m_names, local.names);
        return answer;
    }

    // Goes over the body of `local`, entered with values of the types `params`,
    // and says what it answers. Its parameters are of those types where every
    // round gives such ones to the next, and else Any.
    auto enter(Local& local, std::vector<Type> params) -> Answer {
        local.params = std::move(params);
        const auto changes = m_changes;
        for (bool settled = local.node->params.empty(); !settled;) {
            local.given.emplace(local.params->begin(), local.params->end());
            auto copy = ir::cloneExpr(*local.node->funBody);
            (void)round(local, copy);
            settled = true;
            for (std::size_t i = 0; i < local.params->size(); ++i) {
                const auto type = (*local.given)[i].value_or(kAny);
                settled = settled && type == (*local.params)[i];
                (*local.params)[i] = type;
            }
            local.given.reset();
        }
        m_changes = changes;
        const auto answer = round(local, local.node->funBody);
        if (answer) {
            m_answers.insert_or_assign(local.node, *answer);
        }
        return answer;
    }

    auto answer(ir::Call& call, Local& local) -> Answer {
        if (local.given) {
            for (std::size_t i = 0; i < call.args.size(); ++i) {
                (*local.given)[i] = joined((*local.given)[i], visit(call.args[i]).value_or(kAny));
            }
            return {};
        }
        if (local.params) {
            for (std::size_t i = 0; i < call.args.size(); ++i) {
                coerce(call.args[i], (*local.params)[i]);
            }
            // A round's answer is the last one's; another way in answers alike.
            const auto known = m_answers.find(local.node);
            return known == m_answers.end() ? Answer{} : known->second;
        }
        std::vector<Type> types;
        for (auto& arg : call.args) {
            types.push_back(visit(arg).value_or(kAny));
        }
        const auto given = types;
        const auto answer = enter(local, std::move(types));
        for (std::size_t i = 0; i < call.args.size(); ++i) {
            convert(call.args[i], given[i], (*local.params)[i]);
        }
        return answer;
    }

    // ── Names ───────────────────────────────────────────────────────────────

    // Binds what `pattern` does, matched against a value that arrives as `type`.
    auto take(Pattern& pattern, const Type& type, Scope& scope, Rebound& rebound) -> void {
        const auto known = std::exchange(pattern.proven.type, type);
        const auto bind = [&](const std::string& name) {
            scope.bind(name, type);
            if (!type.known() && known.known()) {
                rebound.emplace_back(name, known);
            }
        };
        if (pattern.kind == PatKind::Var) {
            bind(pattern.name);
        }
        if (!pattern.alias.empty()) {
            bind(pattern.alias);
        }
        for (auto& part : pattern.args) {
            take(*part, kAny, scope, rebound);
        }
        if (pattern.rest) {
            take(*pattern.rest, kAny, scope, rebound);
        }
    }

    // Goes over `body` with `rebound` bound again before it, where it reads them.
    auto within(ExprPtr& body, const Rebound& rebound, Scope& scope) -> Answer {
        if (rebound.empty()) {
            return visit(body);
        }
        std::set<std::string> read;
        ir::collectFree(*body, {}, read);
        for (const auto& [name, type] : rebound) {
            if (read.contains(name)) {
                scope.bind(name, type);
            }
        }
        const auto answer = visit(body);
        for (const auto& [name, type] : rebound) {
            if (read.contains(name)) {
                auto value = ir::var(name);
                wrap(value, kAny, type);
                ir::Proven proven;
                proven.type = type;
                body = expr(ir::Let{name, std::move(value), std::move(body), std::move(proven)});
            }
        }
        return answer;
    }

    // One way through a match or a function.
    auto
    way(std::vector<ir::PatternPtr>& patterns,
        const std::vector<Type>& types,
        std::optional<ExprPtr>& guard,
        ExprPtr& body) -> Answer {
        Scope scope(m_names);
        Rebound rebound;
        for (std::size_t i = 0; i < patterns.size(); ++i) {
            take(*patterns[i], types[i], scope, rebound);
        }
        if (guard && *guard) {
            coerceBool(*guard);
        }
        return within(body, rebound, scope);
    }

    // Goes over the ways of a match, and has all of them answer alike.
    auto ways(std::vector<ir::MatchClause>& clauses, const std::vector<Type>& types, Answer& answer)
        -> void {
        std::vector<Answer> answers;
        for (auto& clause : clauses) {
            answers.push_back(way(clause.patterns, types, clause.guard, clause.body));
            answer = joined(answer, answers.back());
        }
        for (std::size_t i = 0; i < clauses.size(); ++i) {
            if (answers[i]) {
                convert(clauses[i].body, *answers[i], *answer);
            }
        }
    }

    // ── Expressions ─────────────────────────────────────────────────────────

    // Goes over `e`, puts in the conversions its parts need, and says what it
    // answers.
    auto visit(ExprPtr& e) -> Answer {
        return std::visit([&](auto& n) { return answer(e, n); }, e->node);
    }

    auto answer(ExprPtr&, ir::Lit& n) -> Answer {
        switch (n.kind) {
            case ir::LitKind::Int: return Type{Kind::Integer, {}};
            case ir::LitKind::Float: return Type{Kind::Float, {}};
            case ir::LitKind::String: return Type{Kind::String, {}};
            case ir::LitKind::Char: return Type{Kind::Char, {}};
            case ir::LitKind::Bool: return Type{Kind::Bool, {}};
            case ir::LitKind::EmptyMap: return Type{Kind::Map, {}};
            // A variant without fields too, whose type it does not say.
            case ir::LitKind::Atom:
            case ir::LitKind::None: return kAny;
        }
        return kAny;
    }

    auto answer(ExprPtr&, ir::Var& n) -> Answer {
        const auto found = m_names.find(n.name);
        return found == m_names.end() ? kAny : found->second;
    }

    auto answer(ExprPtr&, ir::Call& n) -> Answer {
        if (auto* local = localOf(n)) {
            return answer(n, *local);
        }
        const auto found =
            n.module.empty() ? m_signatures.find({n.name, n.arity}) : m_signatures.end();
        if (found == m_signatures.end()) {
            coerceAll(n.args, kAny);
            return fails(n) ? Answer{} : kAny;
        }
        for (std::size_t i = 0; i < n.args.size(); ++i) {
            coerce(n.args[i], found->second.params[i]);
        }
        return found->second.result;
    }

    auto answer(ExprPtr&, ir::CallIndirect& n) -> Answer {
        coerce(n.callee, kAny);
        coerceAll(n.args, kAny);
        return kAny;
    }

    // A Bool, or Any: a guard takes no other value for `true`.
    auto coerceBool(ExprPtr& e) -> Answer {
        auto type = visit(e);
        if (type && type->kind != Kind::Bool) {
            convert(e, *type, kAny);
            type = kAny;
        }
        return type;
    }

    auto answer(ExprPtr&, ir::Intrinsic& n) -> Answer {
        const Type boolean{Kind::Bool, {}};
        if (ir::isTypeTest(n.op)) {
            // What it asks for is written out, and stays so.
            coerce(n.args[0], kAny);
            return boolean;
        }
        if (n.op == Op::Not) {
            coerceBool(n.args[0]);
            return boolean;
        }
        if (connective(n.op)) {
            coerceBool(n.args[0]);
            const auto right = coerceBool(n.args[1]);
            return right ? right : boolean;
        }
        if (n.op == Op::Join) {
            coerceAll(n.args, {Kind::String, {}});
            return Type{Kind::String, {}};
        }
        if (n.op == Op::TupleSize) {
            coerceAll(n.args, kAny);
            return Type{Kind::Integer, {}};
        }
        // Arithmetic, and the comparisons.
        if (n.operands != ir::Operands::Unknown && !n.raw) {
            const Type number{
                n.operands == ir::Operands::Integer ? Kind::Integer : Kind::Float, {}};
            coerceAll(n.args, number);
            if (ir::answersBool(n.op)) {
                return boolean;
            }
            // `2 ^ -1` is no Integer.
            const bool leaves = n.op == Op::Pow || n.op == Op::Div;
            return leaves && number.kind == Kind::Integer ? kAny : number;
        }
        std::vector<Answer> types;
        Answer both;
        for (auto& arg : n.args) {
            types.push_back(visit(arg));
            both = joined(both, types.back());
        }
        if (both &&
            (!ir::answersBool(n.op) || both->kind == Kind::Record || both->kind == Kind::Variant ||
             both->kind == Kind::List || both->kind == Kind::Map)) {
            both = kAny;
        }
        for (std::size_t i = 0; i < n.args.size(); ++i) {
            if (types[i]) {
                convert(n.args[i], *types[i], *both);
            }
        }
        if (!ir::answersBool(n.op)) {
            return kAny;
        }
        n.operands = !both                         ? ir::Operands::Unknown
                     : both->kind == Kind::Integer ? ir::Operands::Integer
                     : both->kind == Kind::Float   ? ir::Operands::Float
                                                   : ir::Operands::Unknown;
        return boolean;
    }

    auto answer(ExprPtr&, ir::Let& n) -> Answer {
        auto type = visit(n.value).value_or(kAny);
        if (!type.known() && n.proven.type.known()) {
            convert(n.value, type, n.proven.type);
            type = n.proven.type;
        }
        n.proven.type = type;
        Scope scope(m_names);
        scope.bind(n.name, type);
        return visit(n.body);
    }

    auto answer(ExprPtr&, ir::Seq& n) -> Answer {
        Answer last;
        for (auto& part : n.exprs) {
            last = visit(part);
        }
        return last;
    }

    auto answer(ExprPtr&, ir::Match& n) -> Answer {
        std::vector<Type> types;
        for (std::size_t i = 0; i < n.subjects.size(); ++i) {
            types.push_back(visit(n.subjects[i]).value_or(kAny));
        }
        Answer answer;
        ways(n.clauses, types, answer);
        return answer;
    }

    auto answer(ExprPtr&, ir::Construct& n) -> Answer {
        coerceAll(n.args, kAny);
        return kAny;
    }
    auto answer(ExprPtr&, ir::MakeTuple& n) -> Answer {
        coerceAll(n.elements, kAny);
        return kAny;
    }
    auto answer(ExprPtr&, ir::MakeList& n) -> Answer {
        coerceAll(n.elements, kAny);
        if (n.rest) {
            coerce(*n.rest, {Kind::List, {}});
        }
        return Type{Kind::List, {}};
    }

    auto answer(ExprPtr& e, ir::FieldGet& n) -> Answer {
        coerce(n.record, kAny);
        // Kept as Any: from here on the conversion says what it is.
        const auto type = std::exchange(n.type, kAny);
        if (type.known()) {
            wrap(e, kAny, type);
        }
        return type;
    }

    // One of an earlier round.
    auto answer(ExprPtr&, ir::Convert& n) -> Answer {
        coerce(n.value, n.from);
        return n.to;
    }

    auto answer(ExprPtr&, ir::Lambda& n) -> Answer {
        Scope scope(m_names);
        Rebound rebound;
        for (std::size_t i = 0; i < n.params.size(); ++i) {
            scope.bind(n.params[i], kAny);
            if (i < n.proven.size() && n.proven[i].type.known()) {
                rebound.emplace_back(n.params[i], std::exchange(n.proven[i].type, kAny));
            }
        }
        const auto outer = n.ownReturnScope ? std::exchange(m_result, kAny) : m_result;
        if (const auto type = within(n.body, rebound, scope)) {
            convert(n.body, *type, kAny);
        }
        m_result = outer;
        return kAny;
    }

    auto answer(ExprPtr&, ir::Return& n) -> Answer {
        coerce(n.value, m_result);
        return {};
    }
    auto answer(ExprPtr&, ir::TryThrow& n) -> Answer {
        coerce(n.error, kAny);
        return {};
    }

    auto answer(ExprPtr&, ir::TryCatch& n) -> Answer {
        const auto body = visit(n.body);
        auto answer = body;
        const std::size_t taken = n.clauses.empty() ? 0 : n.clauses.front().patterns.size();
        ways(n.clauses, std::vector<Type>(taken), answer);
        if (body) {
            convert(n.body, *body, *answer);
        }
        return answer;
    }

    auto answer(ExprPtr&, ir::LetRec& n) -> Answer {
        Local local{&n, m_names, {}, {}};
        m_answers.erase(&n);
        const Bound bound(m_locals, n, &local);
        if (entriesOf(n) > 1) {
            (void)enter(local, std::vector<Type>(n.params.size()));
        }
        return visit(n.contBody);
    }

    auto answer(ExprPtr&, ir::Receive& n) -> Answer {
        Scope scope(m_names);
        if (n.senderVar) {
            scope.bind(*n.senderVar, kAny);
        }
        for (auto& clause : n.clauses) {
            std::vector<ir::PatternPtr> pattern;
            pattern.push_back(std::move(clause.pattern));
            if (const auto type = way(pattern, {kAny}, clause.guard, clause.body)) {
                convert(clause.body, *type, kAny);
            }
            clause.pattern = std::move(pattern.front());
        }
        if (n.timeout) {
            coerce(*n.timeout, kAny);
        }
        if (n.afterBody) {
            coerce(*n.afterBody, kAny);
        }
        return kAny;
    }

    std::vector<ir::FunDef>& m_functions;
    std::map<std::pair<std::string, int>, Signature> m_signatures;
    std::map<std::string, Type> m_names;
    Locals m_locals;
    // What the body of a local function answers.
    std::map<const ir::LetRec*, Type> m_answers;
    // What the function being gone over answers.
    Type m_result;
    std::string m_function;
    std::size_t m_changes = 0;
};

} // namespace

auto convertTypes(std::vector<ir::FunDef>& functions) -> std::size_t {
    return Converter(functions).run();
}

} // namespace kex::backend
