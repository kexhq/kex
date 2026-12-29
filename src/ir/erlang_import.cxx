#include "erlang_import.hxx"

#include "../beam/etf.hxx"
#include "../common/backend_tables.hxx"
#include "../common/well_known.hxx"
#include "erlang_operations.hxx"

#include <filesystem>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kex::ir {

namespace {

using beam::Term;
using beam::TermPtr;

// Erlang's variables become `E<Name>`; names the translation makes up are
// `_erl@<n>`, which no Erlang variable can be.
const std::string kVariablePrefix = "E";
const std::string kFreshPrefix = "_erl@";

// The atoms the abstract format, and the code it holds, give a meaning to.
namespace atoms {
// A binary element's size and type when the source wrote none.
const std::string kDefault = "default";
const std::string kAndalso = "andalso";
const std::string kOrelse = "orelse";
const std::string kSend = "!";
const std::string kDebugInfoV1 = "debug_info_v1";
const std::string kAbstractCode = "erl_abstract_code";
const std::string kModule = "module";
const std::string kExport = "export";
} // namespace atoms

// What a form of the abstract format (erl_parse) is, by the atom its tuple
// starts with: the ones this translates, and Other for the rest.
enum class Form {
    Var,
    Integer,
    Atom,
    Bin,
    BinElement,
    String,
    Nil,
    Cons,
    Tuple,
    Match,
    Call,
    Remote,
    Op,
    Case,
    Attribute,
    Function,
    Other,
};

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

auto formOf(const std::vector<TermPtr>& form) -> Form {
    static const std::unordered_map<std::string, Form> tags{
        {"var", Form::Var},
        {"integer", Form::Integer},
        {"atom", Form::Atom},
        {"bin", Form::Bin},
        {"bin_element", Form::BinElement},
        {"string", Form::String},
        {"nil", Form::Nil},
        {"cons", Form::Cons},
        {"tuple", Form::Tuple},
        {"match", Form::Match},
        {"call", Form::Call},
        {"remote", Form::Remote},
        {"op", Form::Op},
        {"case", Form::Case},
        {"attribute", Form::Attribute},
        {"function", Form::Function}};
    const auto found = tags.find(atomOf(at(form, 0)));
    return found == tags.end() ? Form::Other : found->second;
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
        if (formOf(e) != Form::BinElement || !at(e, 3)->isAtom(atoms::kDefault) ||
            !at(e, 4)->isAtom(atoms::kDefault)) {
            throw Unsupported{};
        }
        const auto& value = tupleOf(at(e, 2));
        if (formOf(value) != Form::String) {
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
    if (atom == beam::kTrueAtom || atom == beam::kFalseAtom) {
        return litBool(atom == beam::kTrueAtom);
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
            FunClause out;
            for (const auto& p : at(c, 2)->asList()) {
                out.params.push_back(pattern(p));
            }
            out.guard = guard(at(c, 3)->asList());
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
        return kVariablePrefix + erlang;
    }

    auto fresh() -> std::string {
        return kFreshPrefix + std::to_string(++m_fresh);
    }

    auto pattern(const TermPtr& t) -> PatternPtr {
        const auto& p = tupleOf(t);
        const auto kind = formOf(p);
        auto out = std::make_unique<Pattern>();
        if (kind == Form::Var) {
            const auto& n = atomOf(at(p, 2));
            if (n == names::kWildcard) {
                out->kind = PatKind::Wild;
            } else {
                out->kind = PatKind::Var;
                out->name = name(n);
            }
        } else if (kind == Form::Integer) {
            out->kind = PatKind::Lit;
            out->litKind = LitKind::Int;
            out->litText = integerText(at(p, 2));
        } else if (kind == Form::Atom) {
            const auto& a = atomOf(at(p, 2));
            out->kind = PatKind::Lit;
            if (a == beam::kTrueAtom || a == beam::kFalseAtom) {
                out->litKind = LitKind::Bool;
                out->litText = a;
                out->litBool = a == beam::kTrueAtom;
            } else if (a == names::kNoneConstructor) {
                out->litKind = LitKind::None;
                out->litText = names::kNoneConstructor;
            } else {
                out->litKind = LitKind::Atom;
                out->litText = a;
            }
        } else if (kind == Form::Nil || kind == Form::Cons) {
            out->kind = PatKind::List;
            auto rest = t;
            while (formOf(tupleOf(rest)) == Form::Cons) {
                const auto& cons = tupleOf(rest);
                out->args.push_back(pattern(at(cons, 2)));
                rest = at(cons, 3);
            }
            if (formOf(tupleOf(rest)) != Form::Nil) {
                out->rest = pattern(rest);
            }
        } else if (kind == Form::Tuple) {
            const auto& elements = at(p, 2)->asList();
            const auto tagged = !elements.empty() && formOf(tupleOf(elements[0])) == Form::Atom &&
                                !at(tupleOf(elements[0]), 2)->isAtom(beam::kTrueAtom) &&
                                !at(tupleOf(elements[0]), 2)->isAtom(beam::kFalseAtom);
            out->kind = tagged ? PatKind::Construct : PatKind::Tuple;
            if (tagged) {
                out->tag = atomOf(at(tupleOf(elements[0]), 2));
            }
            for (std::size_t i = tagged ? 1 : 0; i < elements.size(); ++i) {
                out->args.push_back(pattern(elements[i]));
            }
        } else if (kind == Form::Match) {
            // `P = Var` or `Var = P`: P, with the variable bound to the whole.
            const auto& left = tupleOf(at(p, 2));
            const auto& right = tupleOf(at(p, 3));
            const bool leftVar = formOf(left) == Form::Var;
            const auto& v = leftVar ? left : right;
            if (formOf(v) != Form::Var || atomOf(at(v, 2)) == names::kWildcard) {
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
        if (formOf(e) == Form::Match) {
            const auto& left = tupleOf(at(e, 2));
            if (formOf(left) != Form::Var || atomOf(at(left, 2)) == names::kWildcard) {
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
        std::vector<ExprPtr> passed;
        for (const auto& a : args) {
            passed.push_back(atomic(a, binds));
        }
        auto out = std::make_unique<Expr>();
        const auto op =
            module == names::kErlangBifModule ? erlangOperation(fn, args.size()) : std::nullopt;
        if (op) {
            out->node = erlangIntrinsic(*op, std::move(passed));
        } else {
            const auto arity = static_cast<int>(args.size());
            out->node = Call{std::move(module), fn, arity, std::move(passed)};
        }
        return wrap(std::move(binds), std::move(out));
    }

    auto expr(const TermPtr& t) -> ExprPtr {
        const auto& e = tupleOf(t);
        const auto kind = formOf(e);
        if (kind == Form::Var) {
            const auto& n = atomOf(at(e, 2));
            if (n == names::kWildcard) {
                throw Unsupported{};
            }
            return var(name(n));
        }
        if (kind == Form::Integer) {
            return lit(LitKind::Int, integerText(at(e, 2)));
        }
        if (kind == Form::Atom) {
            return litOf(atomOf(at(e, 2)));
        }
        if (kind == Form::Bin) {
            return lit(LitKind::String, binaryText(e));
        }
        if (kind == Form::Nil || kind == Form::Cons) {
            std::vector<std::pair<std::string, ExprPtr>> binds;
            MakeList list;
            auto rest = t;
            while (formOf(tupleOf(rest)) == Form::Cons) {
                const auto& cons = tupleOf(rest);
                list.elements.push_back(atomic(at(cons, 2), binds));
                rest = at(cons, 3);
            }
            if (formOf(tupleOf(rest)) != Form::Nil) {
                list.rest = atomic(rest, binds);
            }
            auto out = std::make_unique<Expr>();
            out->node = std::move(list);
            return wrap(std::move(binds), std::move(out));
        }
        if (kind == Form::Tuple) {
            std::vector<std::pair<std::string, ExprPtr>> binds;
            const auto& elements = at(e, 2)->asList();
            const auto tagged = !elements.empty() && formOf(tupleOf(elements[0])) == Form::Atom &&
                                !at(tupleOf(elements[0]), 2)->isAtom(beam::kTrueAtom) &&
                                !at(tupleOf(elements[0]), 2)->isAtom(beam::kFalseAtom);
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
        if (kind == Form::Call) {
            const auto& callee = tupleOf(at(e, 2));
            const auto& args = at(e, 3)->asList();
            const auto arity = static_cast<int>(args.size());
            if (formOf(callee) == Form::Remote) {
                const auto& m = tupleOf(at(callee, 2));
                const auto& f = tupleOf(at(callee, 3));
                if (formOf(m) != Form::Atom || formOf(f) != Form::Atom) {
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
            if (formOf(callee) != Form::Atom) {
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
            return call(names::kErlangBifModule, fn, args);
        }
        if (kind == Form::Op) {
            const auto& op = atomOf(at(e, 2));
            if (op == atoms::kAndalso || op == atoms::kOrelse || op == atoms::kSend) {
                throw Unsupported{};
            }
            std::vector<TermPtr> args(e.begin() + 3, e.end());
            return call(names::kErlangBifModule, op, args);
        }
        if (kind == Form::Case) {
            std::vector<std::pair<std::string, ExprPtr>> binds;
            Match m;
            m.subjects.push_back(atomic(at(e, 2), binds));
            for (const auto& clause : at(e, 3)->asList()) {
                const auto& c = tupleOf(clause);
                if (at(c, 2)->asList().size() != 1) {
                    throw Unsupported{};
                }
                MatchClause out;
                out.patterns.push_back(pattern(at(c, 2)->asList()[0]));
                out.guard = guard(at(c, 3)->asList());
                out.body = body(at(c, 4)->asList(), 0);
                m.clauses.push_back(std::move(out));
            }
            // What Erlang raises for a value no clause takes: a Core `case`
            // must take every value.
            const auto& last = *m.clauses.back().patterns[0];
            if (m.clauses.back().guard ||
                (last.kind != PatKind::Var && last.kind != PatKind::Wild)) {
                m.clauses.push_back(caseClauseFallback());
            }
            auto out = std::make_unique<Expr>();
            out->node = std::move(m);
            return wrap(std::move(binds), std::move(out));
        }
        throw Unsupported{};
    }

    // A clause's guard: alternatives (`;`), each a list of tests (`,`), as
    // one expression of `and`, `or` and `not`. Those evaluate every operand,
    // where Erlang stops at the first that decides, and a test that raises
    // in a Core guard can escape it (emit_core's takePatGuards), so only
    // tests that cannot raise are taken: type tests and comparisons, of
    // variables and literals. With nothing to raise, evaluating them all
    // answers as Erlang does. None when the clause has no guard.
    auto guard(const std::vector<TermPtr>& alternatives) -> std::optional<ExprPtr> {
        if (alternatives.empty()) {
            return std::nullopt;
        }
        ExprPtr any;
        for (const auto& alternative : alternatives) {
            ExprPtr all;
            for (const auto& test : alternative->asList()) {
                all = joined(Op::Both, std::move(all), guardTest(test));
            }
            if (!all) {
                throw Unsupported{};
            }
            any = joined(Op::Either, std::move(any), std::move(all));
        }
        return any;
    }

    // `left op right`, or `right` alone when there is no `left` yet.
    static auto joined(Op op, ExprPtr left, ExprPtr right) -> ExprPtr {
        if (!left) {
            return right;
        }
        return operation(op, std::move(left), std::move(right));
    }

    template <typename... Args>
    static auto operation(Op op, Args... args) -> ExprPtr {
        std::vector<ExprPtr> operands;
        (operands.push_back(std::move(args)), ...);
        auto out = std::make_unique<Expr>();
        out->node = erlangIntrinsic(op, std::move(operands));
        return out;
    }

    auto guardTest(const TermPtr& t) -> ExprPtr {
        const auto& e = tupleOf(t);
        const auto kind = formOf(e);
        if (kind == Form::Var || kind == Form::Atom) {
            return guardOperand(t);
        }
        if (kind == Form::Op) {
            const auto& name = atomOf(at(e, 2));
            const auto op = name == atoms::kAndalso  ? std::optional{Op::Both}
                            : name == atoms::kOrelse ? std::optional{Op::Either}
                                                     : erlangOperation(name, e.size() - 3);
            if (!op || !answersBool(*op)) {
                throw Unsupported{};
            }
            if (*op == Op::Not) {
                return operation(*op, guardTest(at(e, 3)));
            }
            const bool joins = *op == Op::Both || *op == Op::Either;
            return joins ? operation(*op, guardTest(at(e, 3)), guardTest(at(e, 4)))
                         : operation(*op, guardOperand(at(e, 3)), guardOperand(at(e, 4)));
        }
        if (kind == Form::Call) {
            const auto& callee = tupleOf(at(e, 2));
            const auto& args = at(e, 3)->asList();
            std::string fn;
            if (formOf(callee) == Form::Atom) {
                fn = atomOf(at(callee, 2));
            } else if (
                formOf(callee) == Form::Remote && formOf(tupleOf(at(callee, 2))) == Form::Atom &&
                atomOf(at(tupleOf(at(callee, 2)), 2)) == names::kErlangBifModule &&
                formOf(tupleOf(at(callee, 3))) == Form::Atom) {
                fn = atomOf(at(tupleOf(at(callee, 3)), 2));
            }
            if (args.size() == 1 && isTypeTest(fn)) {
                Call test{names::kErlangBifModule, fn, 1, {}};
                test.args.push_back(guardOperand(args[0]));
                auto out = std::make_unique<Expr>();
                out->node = std::move(test);
                return out;
            }
        }
        throw Unsupported{};
    }

    // What a guard test reads: a variable or a literal.
    auto guardOperand(const TermPtr& t) -> ExprPtr {
        switch (formOf(tupleOf(t))) {
            case Form::Var:
            case Form::Integer:
            case Form::Atom:
            case Form::Nil: return expr(t);
            default: throw Unsupported{};
        }
    }

    static auto caseClauseFallback() -> MatchClause {
        MatchClause fallback;
        auto any = std::make_unique<Pattern>();
        any->kind = PatKind::Wild;
        fallback.patterns.push_back(std::move(any));
        Call raise{names::kErlangBifModule, names::kErlangError, 1, {}};
        raise.args.push_back(lit(LitKind::Atom, names::kCaseClause));
        auto raised = std::make_unique<Expr>();
        raised->node = std::move(raise);
        fallback.body = std::move(raised);
        return fallback;
    }
};

} // namespace

auto importErlangFunctions(const beam::BeamFile& beam) -> std::vector<FunDef> {
    const auto* chunk = beam.findChunk(beam::DEBUG_INFO_CHUNK_ID);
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
        if (!at(top, 0)->isAtom(atoms::kDebugInfoV1) || !at(top, 1)->isAtom(atoms::kAbstractCode)) {
            return {};
        }
        const auto& forms = at(tupleOf(at(top, 2)), 0)->asList();
        std::string module;
        std::set<std::pair<std::string, int>> exported;
        std::set<std::pair<std::string, int>> defined;
        for (const auto& form : forms) {
            const auto& f = tupleOf(form);
            const auto kind = formOf(f);
            if (kind == Form::Attribute && at(f, 2)->isAtom(atoms::kModule)) {
                module = atomOf(at(f, 3));
            } else if (kind == Form::Attribute && at(f, 2)->isAtom(atoms::kExport)) {
                for (const auto& e : at(f, 3)->asList()) {
                    const auto& pair = tupleOf(e);
                    exported.insert({atomOf(at(pair, 0)), static_cast<int>(at(pair, 1)->asInt())});
                }
            } else if (kind == Form::Function) {
                defined.insert({atomOf(at(f, 2)), static_cast<int>(at(f, 3)->asInt())});
            }
        }
        for (const auto& form : forms) {
            const auto& f = tupleOf(form);
            if (formOf(f) != Form::Function) {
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
    // Only the runtime's own modules are read: their abstract code is kept
    // uncompressed by tools/runtime/keep_abstract_code.escript.
    if (runtimeDir.empty() || !module.starts_with(kIntrinsicModulePrefix)) {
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
