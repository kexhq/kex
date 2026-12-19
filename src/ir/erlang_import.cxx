#include "erlang_import.hxx"

#include "../beam/etf.hxx"
#include "../common/well_known.hxx"

#include <filesystem>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace kex::ir {

namespace {

using beam::Term;
using beam::TermPtr;

// A construct outside what translates: the function is left out.
struct Unsupported {};

auto atomOf(const TermPtr& t) -> const std::string& {
    if (!t || !t->isAtom()) {
        throw Unsupported{};
    }
    return t->asAtom();
}

auto tupleOf(const TermPtr& t) -> const std::vector<TermPtr>& {
    if (!t || !std::holds_alternative<Term::Tuple>(t->value)) {
        throw Unsupported{};
    }
    return t->asTuple();
}

auto at(const std::vector<TermPtr>& elements, std::size_t i) -> const TermPtr& {
    if (i >= elements.size()) {
        throw Unsupported{};
    }
    return elements[i];
}

// The text of an integer literal, small or big.
auto integerText(const TermPtr& t) -> std::string {
    if (std::holds_alternative<Term::Int>(t->value)) {
        return std::to_string(t->asInt());
    }
    if (std::holds_alternative<Term::BigInt>(t->value)) {
        return t->asBigInt().get_str();
    }
    throw Unsupported{};
}

// `{bin, _, [{bin_element, _, {string, _, Chars}, default, default}]}` of
// ASCII characters: a binary literal, the bytes Kex keeps a String as.
auto binaryText(const std::vector<TermPtr>& bin) -> std::string {
    std::string text;
    for (const auto& element : at(bin, 2)->asList()) {
        const auto& e = tupleOf(element);
        if (atomOf(at(e, 0)) != "bin_element" || !at(e, 3)->isAtom("default") ||
            !at(e, 4)->isAtom("default")) {
            throw Unsupported{};
        }
        const auto& value = tupleOf(at(e, 2));
        if (atomOf(at(value, 0)) != "string") {
            throw Unsupported{};
        }
        for (const auto& c : at(value, 2)->asList()) {
            const auto code = c->asInt();
            if (code < 0 || code > 127) {
                throw Unsupported{};
            }
            text += static_cast<char>(code);
        }
    }
    return text;
}

auto litOf(const std::string& atom) -> ExprPtr {
    if (atom == "true" || atom == "false") {
        return litBool(atom == "true");
    }
    if (atom == names::kNoneConstructor) {
        return lit(LitKind::None, names::kNoneConstructor);
    }
    return lit(LitKind::Atom, atom);
}

class Translator {
public:
    Translator(
        std::string module,
        const std::set<std::pair<std::string, int>>& exported,
        const std::set<std::pair<std::string, int>>& defined)
        : m_module(std::move(module)), m_exported(exported), m_defined(defined) {}

    auto function(const std::vector<TermPtr>& form) -> FunDef {
        FunDef fn;
        fn.name = atomOf(at(form, 2));
        fn.arity = static_cast<int>(at(form, 3)->asInt());
        fn.exported = true;
        for (const auto& clause : at(form, 4)->asList()) {
            const auto& c = tupleOf(clause);
            if (!at(c, 3)->asList().empty()) {
                throw Unsupported{}; // a guard
            }
            FunClause out;
            for (const auto& p : at(c, 2)->asList()) {
                out.params.push_back(pattern(p));
            }
            out.body = body(at(c, 4)->asList(), 0);
            fn.clauses.push_back(std::move(out));
        }
        return fn;
    }

private:
    std::string m_module;
    const std::set<std::pair<std::string, int>>& m_exported;
    const std::set<std::pair<std::string, int>>& m_defined;
    int m_fresh = 0;

    // Erlang's variable names, kept apart from the fresh ones below.
    static auto name(const std::string& erlang) -> std::string {
        return "E" + erlang;
    }

    auto fresh() -> std::string {
        return "_erl@" + std::to_string(++m_fresh);
    }

    auto pattern(const TermPtr& t) -> PatternPtr {
        const auto& p = tupleOf(t);
        const auto& kind = atomOf(at(p, 0));
        auto out = std::make_unique<Pattern>();
        if (kind == "var") {
            const auto& n = atomOf(at(p, 2));
            if (n == "_") {
                out->kind = PatKind::Wild;
            } else {
                out->kind = PatKind::Var;
                out->name = name(n);
            }
        } else if (kind == "integer") {
            out->kind = PatKind::Lit;
            out->litKind = LitKind::Int;
            out->litText = integerText(at(p, 2));
        } else if (kind == "atom") {
            const auto& a = atomOf(at(p, 2));
            out->kind = PatKind::Lit;
            if (a == "true" || a == "false") {
                out->litKind = LitKind::Bool;
                out->litText = a;
                out->litBool = a == "true";
            } else if (a == names::kNoneConstructor) {
                out->litKind = LitKind::None;
                out->litText = names::kNoneConstructor;
            } else {
                out->litKind = LitKind::Atom;
                out->litText = a;
            }
        } else if (kind == "nil" || kind == "cons") {
            out->kind = PatKind::List;
            auto rest = t;
            while (atomOf(at(tupleOf(rest), 0)) == "cons") {
                const auto& cons = tupleOf(rest);
                out->args.push_back(pattern(at(cons, 2)));
                rest = at(cons, 3);
            }
            if (atomOf(at(tupleOf(rest), 0)) != "nil") {
                out->rest = pattern(rest);
            }
        } else if (kind == "tuple") {
            const auto& elements = at(p, 2)->asList();
            const auto tagged = !elements.empty() &&
                                atomOf(at(tupleOf(elements[0]), 0)) == "atom" &&
                                !at(tupleOf(elements[0]), 2)->isAtom("true") &&
                                !at(tupleOf(elements[0]), 2)->isAtom("false");
            out->kind = tagged ? PatKind::Construct : PatKind::Tuple;
            if (tagged) {
                out->tag = atomOf(at(tupleOf(elements[0]), 2));
            }
            for (std::size_t i = tagged ? 1 : 0; i < elements.size(); ++i) {
                out->args.push_back(pattern(elements[i]));
            }
        } else if (kind == "match") {
            // `P = Var` or `Var = P`: P, with the variable bound to the whole.
            const auto& left = tupleOf(at(p, 2));
            const auto& right = tupleOf(at(p, 3));
            const bool leftVar = atomOf(at(left, 0)) == "var";
            const auto& v = leftVar ? left : right;
            if (atomOf(at(v, 0)) != "var" || atomOf(at(v, 2)) == "_") {
                throw Unsupported{};
            }
            out = pattern(leftVar ? at(p, 3) : at(p, 2));
            if (!out->alias.empty() || out->kind == PatKind::Var) {
                throw Unsupported{};
            }
            out->alias = name(atomOf(at(v, 2)));
        } else {
            throw Unsupported{};
        }
        return out;
    }

    // `exprs[from..]`, a clause body: `X = E` binds X over the rest; any
    // other expression before the last is run for its effect.
    auto body(const std::vector<TermPtr>& exprs, std::size_t from) -> ExprPtr {
        if (from >= exprs.size()) {
            throw Unsupported{};
        }
        if (from + 1 == exprs.size()) {
            return expr(exprs[from]);
        }
        const auto& e = tupleOf(exprs[from]);
        std::string bound = fresh();
        ExprPtr value;
        if (atomOf(at(e, 0)) == "match") {
            const auto& left = tupleOf(at(e, 2));
            if (atomOf(at(left, 0)) != "var" || atomOf(at(left, 2)) == "_") {
                throw Unsupported{};
            }
            bound = name(atomOf(at(left, 2)));
            value = expr(at(e, 3));
        } else {
            value = expr(exprs[from]);
        }
        auto out = std::make_unique<Expr>();
        out->node = Let{bound, std::move(value), body(exprs, from + 1)};
        return out;
    }

    // Arguments must be names or literals: anything else is bound first, in
    // `binds`, and wrapped around the expression that reads it.
    auto atomic(const TermPtr& t, std::vector<std::pair<std::string, ExprPtr>>& binds) -> ExprPtr {
        auto e = expr(t);
        if (std::holds_alternative<Var>(e->node) || std::holds_alternative<Lit>(e->node)) {
            return e;
        }
        auto n = fresh();
        binds.emplace_back(n, std::move(e));
        return var(n);
    }

    static auto wrap(std::vector<std::pair<std::string, ExprPtr>> binds, ExprPtr e) -> ExprPtr {
        for (auto i = binds.size(); i-- > 0;) {
            auto out = std::make_unique<Expr>();
            out->node = Let{binds[i].first, std::move(binds[i].second), std::move(e)};
            e = std::move(out);
        }
        return e;
    }

    auto call(std::string module, const std::string& fn, const std::vector<TermPtr>& args)
        -> ExprPtr {
        std::vector<std::pair<std::string, ExprPtr>> binds;
        Call c;
        c.module = std::move(module);
        c.name = fn;
        c.arity = static_cast<int>(args.size());
        for (const auto& a : args) {
            c.args.push_back(atomic(a, binds));
        }
        auto out = std::make_unique<Expr>();
        out->node = std::move(c);
        return wrap(std::move(binds), std::move(out));
    }

    auto expr(const TermPtr& t) -> ExprPtr {
        const auto& e = tupleOf(t);
        const auto& kind = atomOf(at(e, 0));
        if (kind == "var") {
            const auto& n = atomOf(at(e, 2));
            if (n == "_") {
                throw Unsupported{};
            }
            return var(name(n));
        }
        if (kind == "integer") {
            return lit(LitKind::Int, integerText(at(e, 2)));
        }
        if (kind == "atom") {
            return litOf(atomOf(at(e, 2)));
        }
        if (kind == "bin") {
            return lit(LitKind::String, binaryText(e));
        }
        if (kind == "nil" || kind == "cons") {
            std::vector<std::pair<std::string, ExprPtr>> binds;
            MakeList list;
            auto rest = t;
            while (atomOf(at(tupleOf(rest), 0)) == "cons") {
                const auto& cons = tupleOf(rest);
                list.elements.push_back(atomic(at(cons, 2), binds));
                rest = at(cons, 3);
            }
            if (atomOf(at(tupleOf(rest), 0)) != "nil") {
                list.rest = atomic(rest, binds);
            }
            auto out = std::make_unique<Expr>();
            out->node = std::move(list);
            return wrap(std::move(binds), std::move(out));
        }
        if (kind == "tuple") {
            std::vector<std::pair<std::string, ExprPtr>> binds;
            const auto& elements = at(e, 2)->asList();
            const auto tagged = !elements.empty() &&
                                atomOf(at(tupleOf(elements[0]), 0)) == "atom" &&
                                !at(tupleOf(elements[0]), 2)->isAtom("true") &&
                                !at(tupleOf(elements[0]), 2)->isAtom("false");
            std::vector<ExprPtr> args;
            for (std::size_t i = tagged ? 1 : 0; i < elements.size(); ++i) {
                args.push_back(atomic(elements[i], binds));
            }
            auto out = std::make_unique<Expr>();
            if (tagged) {
                out->node = Construct{atomOf(at(tupleOf(elements[0]), 2)), std::move(args)};
            } else {
                out->node = MakeTuple{std::move(args)};
            }
            return wrap(std::move(binds), std::move(out));
        }
        if (kind == "call") {
            const auto& callee = tupleOf(at(e, 2));
            const auto& args = at(e, 3)->asList();
            const auto arity = static_cast<int>(args.size());
            if (atomOf(at(callee, 0)) == "remote") {
                const auto& m = tupleOf(at(callee, 2));
                const auto& f = tupleOf(at(callee, 3));
                if (atomOf(at(m, 0)) != "atom" || atomOf(at(f, 0)) != "atom") {
                    throw Unsupported{};
                }
                const auto& module = atomOf(at(m, 2));
                const auto& fn = atomOf(at(f, 2));
                // A call of this module by name is a call of its exports.
                if (module == m_module && !m_exported.contains({fn, arity})) {
                    throw Unsupported{};
                }
                return call(module, fn, args);
            }
            if (atomOf(at(callee, 0)) != "atom") {
                throw Unsupported{};
            }
            const auto& fn = atomOf(at(callee, 2));
            // A function of this module: the copy calls it from another
            // module, which reaches only its exports. A name the module does
            // not define is one of the BIFs Erlang imports into every module.
            if (m_defined.contains({fn, arity})) {
                if (!m_exported.contains({fn, arity})) {
                    throw Unsupported{};
                }
                return call(m_module, fn, args);
            }
            return call("erlang", fn, args);
        }
        if (kind == "op") {
            const auto& op = atomOf(at(e, 2));
            if (op == "andalso" || op == "orelse" || op == "!") {
                throw Unsupported{};
            }
            std::vector<TermPtr> args(e.begin() + 3, e.end());
            return call("erlang", op, args);
        }
        if (kind == "case") {
            std::vector<std::pair<std::string, ExprPtr>> binds;
            Match m;
            m.subjects.push_back(atomic(at(e, 2), binds));
            for (const auto& clause : at(e, 3)->asList()) {
                const auto& c = tupleOf(clause);
                if (at(c, 2)->asList().size() != 1 || !at(c, 3)->asList().empty()) {
                    throw Unsupported{};
                }
                MatchClause out;
                out.patterns.push_back(pattern(at(c, 2)->asList()[0]));
                out.body = body(at(c, 4)->asList(), 0);
                m.clauses.push_back(std::move(out));
            }
            // What Erlang raises for a value no clause takes: a Core `case`
            // must take every value.
            const auto& last = *m.clauses.back().patterns[0];
            if (last.kind != PatKind::Var && last.kind != PatKind::Wild) {
                m.clauses.push_back(caseClauseFallback());
            }
            auto out = std::make_unique<Expr>();
            out->node = std::move(m);
            return wrap(std::move(binds), std::move(out));
        }
        throw Unsupported{};
    }

    static auto caseClauseFallback() -> MatchClause {
        MatchClause fallback;
        auto any = std::make_unique<Pattern>();
        any->kind = PatKind::Wild;
        fallback.patterns.push_back(std::move(any));
        Call raise{"erlang", "error", 1, {}};
        raise.args.push_back(lit(LitKind::Atom, "case_clause"));
        auto raised = std::make_unique<Expr>();
        raised->node = std::move(raise);
        fallback.body = std::move(raised);
        return fallback;
    }
};

} // namespace

auto importErlangFunctions(const beam::BeamFile& beam) -> std::vector<FunDef> {
    const auto* chunk = beam.findChunk("Dbgi");
    if (!chunk || chunk->data.size() < 2) {
        return {};
    }
    // {debug_info_v1, erl_abstract_code, {Forms, Options}}; a compressed
    // chunk (erlc's own) is not read.
    TermPtr info;
    try {
        info = beam::decodeEtf(chunk->data);
    } catch (const std::exception&) {
        return {};
    }
    std::vector<FunDef> out;
    try {
        const auto& top = tupleOf(info);
        if (!at(top, 0)->isAtom("debug_info_v1") || !at(top, 1)->isAtom("erl_abstract_code")) {
            return {};
        }
        const auto& forms = at(tupleOf(at(top, 2)), 0)->asList();
        std::string module;
        std::set<std::pair<std::string, int>> exported;
        std::set<std::pair<std::string, int>> defined;
        for (const auto& form : forms) {
            const auto& f = tupleOf(form);
            const auto& kind = atomOf(at(f, 0));
            if (kind == "attribute" && at(f, 2)->isAtom("module")) {
                module = atomOf(at(f, 3));
            } else if (kind == "attribute" && at(f, 2)->isAtom("export")) {
                for (const auto& e : at(f, 3)->asList()) {
                    const auto& pair = tupleOf(e);
                    exported.insert({atomOf(at(pair, 0)), static_cast<int>(at(pair, 1)->asInt())});
                }
            } else if (kind == "function") {
                defined.insert({atomOf(at(f, 2)), static_cast<int>(at(f, 3)->asInt())});
            }
        }
        for (const auto& form : forms) {
            const auto& f = tupleOf(form);
            if (!at(f, 0)->isAtom("function")) {
                continue;
            }
            const std::pair<std::string, int> key{
                atomOf(at(f, 2)), static_cast<int>(at(f, 3)->asInt())};
            if (!exported.contains(key)) {
                continue;
            }
            try {
                Translator translator(module, exported, defined);
                out.push_back(translator.function(f));
            } catch (const Unsupported&) {
            } catch (const std::exception&) {}
        }
    } catch (const Unsupported&) {
        return {};
    } catch (const std::exception&) {
        return {};
    }
    return out;
}

auto importRuntimeFunctions(const std::string& runtimeDir, const std::string& module)
    -> std::vector<FunDef> {
    if (runtimeDir.empty() || !module.starts_with("kex_intrinsic_")) {
        return {};
    }
    const auto path = std::filesystem::path(runtimeDir) / (module + ".beam");
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        return {};
    }
    try {
        return importErlangFunctions(beam::readBeamFile(path.string()));
    } catch (const std::exception&) {
        return {};
    }
}

} // namespace kex::ir
