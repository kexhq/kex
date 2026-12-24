#include "simplify.hxx"

#include "call_rewrites.hxx"

#include "../clone.hxx"
#include "../walk.hxx"
#include "../../common/backend_tables.hxx"

#include <gmpxx.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace kex::ir {

namespace {

template <typename Node>
auto exprOf(Node n) -> ExprPtr {
    auto e = std::make_unique<Expr>();
    e->node = std::move(n);
    return e;
}

// ---- What the pass knows of a value ---------------------------------------

struct Term;
using TermPtr = std::shared_ptr<const Term>;
struct Term {
    enum class Kind { Int, Float, Atom, Binary, Tuple };
    Kind kind = Kind::Atom;
    mpz_class integer;
    double real = 0;
    std::string text;              // Atom: its name; Binary: its bytes; Float: as written
    std::vector<TermPtr> elements; // Tuple: each element, null where unknown
};

auto intTerm(mpz_class v) -> TermPtr {
    auto t = std::make_shared<Term>();
    t->kind = Term::Kind::Int;
    t->integer = std::move(v);
    return t;
}

auto atomTerm(std::string name) -> TermPtr {
    auto t = std::make_shared<Term>();
    t->kind = Term::Kind::Atom;
    t->text = std::move(name);
    return t;
}

auto boolTerm(bool b) -> TermPtr {
    return atomTerm(b ? "true" : "false");
}

// The text Core Erlang reads back as `d`, or none for a value it has no
// literal for (an infinity, a NaN).
auto floatText(double d) -> std::optional<std::string> {
    if (!std::isfinite(d)) {
        return std::nullopt;
    }
    char buffer[64];
    const auto [end, error] = std::to_chars(buffer, buffer + sizeof buffer, d);
    if (error != std::errc{}) {
        return std::nullopt;
    }
    std::string text(buffer, end);
    const auto exponent = text.find_first_of("eE");
    auto mantissa = text.substr(0, exponent);
    if (mantissa.find('.') == std::string::npos) {
        mantissa += ".0";
    }
    if (exponent == std::string::npos) {
        return mantissa;
    }
    auto power = text.substr(exponent + 1);
    if (!power.empty() && power[0] == '+') {
        power.erase(0, 1);
    }
    return mantissa + "e" + power;
}

auto floatTerm(double d) -> TermPtr {
    const auto text = floatText(d);
    if (!text) {
        return nullptr;
    }
    auto t = std::make_shared<Term>();
    t->kind = Term::Kind::Float;
    t->real = d;
    t->text = *text;
    return t;
}

auto isDecimal(const std::string& s) -> bool {
    const std::size_t start = !s.empty() && s[0] == '-' ? 1 : 0;
    if (s.size() == start) {
        return false;
    }
    for (std::size_t i = start; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }
    return true;
}

auto termOfLit(const Lit& l) -> TermPtr {
    switch (l.kind) {
        case LitKind::Int: return isDecimal(l.text) ? intTerm(mpz_class(l.text, 10)) : nullptr;
        case LitKind::Float: {
            double d = 0;
            const auto* first = l.text.data();
            const auto* last = first + l.text.size();
            const auto [end, error] = std::from_chars(first, last, d);
            if (error != std::errc{} || end != last) {
                return nullptr;
            }
            auto t = std::make_shared<Term>();
            t->kind = Term::Kind::Float;
            t->real = d;
            t->text = l.text;
            return t;
        }
        case LitKind::Bool: return boolTerm(l.boolValue);
        case LitKind::None: return atomTerm("None");
        case LitKind::Atom: return atomTerm(l.text);
        case LitKind::String: {
            auto t = std::make_shared<Term>();
            t->kind = Term::Kind::Binary;
            t->text = l.text;
            return t;
        }
        default: return nullptr;
    }
}

// The literal for `t`, or null for a tuple (which stays the expression that
// builds it).
auto litOf(const Term& t) -> ExprPtr {
    switch (t.kind) {
        case Term::Kind::Int: return lit(LitKind::Int, t.integer.get_str());
        case Term::Kind::Float: return lit(LitKind::Float, t.text);
        case Term::Kind::Atom:
            if (t.text == "true" || t.text == "false") {
                return litBool(t.text == "true");
            }
            return lit(LitKind::Atom, t.text);
        case Term::Kind::Binary: return lit(LitKind::String, t.text);
        case Term::Kind::Tuple: return nullptr;
    }
    return nullptr;
}

enum class Tri { No, Yes, Unknown };

auto isNumber(const TermPtr& t) -> bool {
    return t && (t->kind == Term::Kind::Int || t->kind == Term::Kind::Float);
}

// A float the integer converts to exactly, as Erlang converts it.
auto exactDouble(const mpz_class& v) -> std::optional<double> {
    if (mpz_sizeinbase(v.get_mpz_t(), 2) > 53) {
        return std::nullopt;
    }
    return v.get_d();
}

auto asDouble(const Term& t) -> std::optional<double> {
    return t.kind == Term::Kind::Float ? std::optional<double>(t.real) : exactDouble(t.integer);
}

// `a =:= b`.
auto exactlyEqual(const TermPtr& a, const TermPtr& b) -> Tri {
    if (!a || !b) {
        return Tri::Unknown;
    }
    if (a->kind != b->kind) {
        return Tri::No;
    }
    switch (a->kind) {
        case Term::Kind::Int: return a->integer == b->integer ? Tri::Yes : Tri::No;
        case Term::Kind::Float:
            // 0.0 and -0.0 differ to =:= on some releases and not on others.
            if (a->real == 0 || b->real == 0) {
                return Tri::Unknown;
            }
            return a->real == b->real ? Tri::Yes : Tri::No;
        case Term::Kind::Atom:
        case Term::Kind::Binary: return a->text == b->text ? Tri::Yes : Tri::No;
        case Term::Kind::Tuple: {
            if (a->elements.size() != b->elements.size()) {
                return Tri::No;
            }
            Tri all = Tri::Yes;
            for (std::size_t i = 0; i < a->elements.size(); ++i) {
                const auto each = exactlyEqual(a->elements[i], b->elements[i]);
                if (each == Tri::No) {
                    return Tri::No;
                }
                if (each == Tri::Unknown) {
                    all = Tri::Unknown;
                }
            }
            return all;
        }
    }
    return Tri::Unknown;
}

// The order of two numbers: negative, zero or positive; none for anything
// else, or a pair that does not convert exactly.
auto compareNumbers(const TermPtr& a, const TermPtr& b) -> std::optional<int> {
    if (!isNumber(a) || !isNumber(b)) {
        return std::nullopt;
    }
    if (a->kind == Term::Kind::Int && b->kind == Term::Kind::Int) {
        return cmp(a->integer, b->integer);
    }
    const auto x = asDouble(*a);
    const auto y = asDouble(*b);
    if (!x || !y) {
        return std::nullopt;
    }
    return *x < *y ? -1 : *x > *y ? 1 : 0;
}

// `a == b`: numbers by value, anything else as =:=.
auto equalAsNumbers(const TermPtr& a, const TermPtr& b) -> Tri {
    if (isNumber(a) && isNumber(b)) {
        const auto order = compareNumbers(a, b);
        return !order ? Tri::Unknown : *order == 0 ? Tri::Yes : Tri::No;
    }
    if (isNumber(a) != isNumber(b) && a && b) {
        return Tri::No;
    }
    return exactlyEqual(a, b);
}

auto triTerm(Tri t) -> TermPtr {
    return t == Tri::Unknown ? nullptr : boolTerm(t == Tri::Yes);
}

auto boolOf(const TermPtr& t) -> std::optional<bool> {
    if (!t || t->kind != Term::Kind::Atom || (t->text != "true" && t->text != "false")) {
        return std::nullopt;
    }
    return t->text == "true";
}

// `a op b` on two numbers, as the BEAM answers it; none where it would fail
// or the answer has no literal.
auto arithmetic(char op, const TermPtr& a, const TermPtr& b) -> TermPtr {
    if (!isNumber(a) || !isNumber(b)) {
        return nullptr;
    }
    if (a->kind == Term::Kind::Int && b->kind == Term::Kind::Int) {
        switch (op) {
            case '+': return intTerm(a->integer + b->integer);
            case '-': return intTerm(a->integer - b->integer);
            case '*': return intTerm(a->integer * b->integer);
            default: return nullptr;
        }
    }
    const auto x = asDouble(*a);
    const auto y = asDouble(*b);
    if (!x || !y) {
        return nullptr;
    }
    switch (op) {
        case '+': return floatTerm(*x + *y);
        case '-': return floatTerm(*x - *y);
        case '*': return floatTerm(*x * *y);
        default: return nullptr;
    }
}

// Erlang's `div` and `rem` on two integers: truncated, as Kex's `/` is.
auto division(bool remainder, const TermPtr& a, const TermPtr& b) -> TermPtr {
    if (!a || !b || a->kind != Term::Kind::Int || b->kind != Term::Kind::Int || b->integer == 0) {
        return nullptr;
    }
    mpz_class out;
    if (remainder) {
        mpz_tdiv_r(out.get_mpz_t(), a->integer.get_mpz_t(), b->integer.get_mpz_t());
    } else {
        mpz_tdiv_q(out.get_mpz_t(), a->integer.get_mpz_t(), b->integer.get_mpz_t());
    }
    return intTerm(out);
}

// Erlang's bit operators on two integers, a negative one as two's complement
// without end, which is GMP's model too.
auto bitwise(const std::string& name, const TermPtr& a, const TermPtr& b) -> TermPtr {
    if (!a || !b || a->kind != Term::Kind::Int || b->kind != Term::Kind::Int) {
        return nullptr;
    }
    if (name == names::kErlangBitAnd) {
        return intTerm(a->integer & b->integer);
    }
    if (name == names::kErlangBitOr) {
        return intTerm(a->integer | b->integer);
    }
    if (name == names::kErlangBitXor) {
        return intTerm(a->integer ^ b->integer);
    }
    const auto distance = literalBitPosition(lit(LitKind::Int, b->integer.get_str()));
    if (!distance) {
        return nullptr;
    }
    if (name == names::kErlangShiftLeft) {
        return intTerm(a->integer << *distance);
    }
    // GMP's `>>` rounds down, as an arithmetic shift does.
    return name == names::kErlangShiftRight ? intTerm(a->integer >> *distance) : nullptr;
}

auto ordered(const std::string& name, const TermPtr& a, const TermPtr& b) -> TermPtr {
    const auto order = compareNumbers(a, b);
    if (!order) {
        return nullptr;
    }
    if (name == "<") {
        return boolTerm(*order < 0);
    }
    if (name == ">") {
        return boolTerm(*order > 0);
    }
    if (name == "=<") {
        return boolTerm(*order <= 0);
    }
    return boolTerm(*order >= 0);
}

// What `module:name(args)` answers, for the calls that answer from their
// arguments alone and cannot fail on them; null for any other.
auto evalCall(const std::string& module, const std::string& name, const std::vector<TermPtr>& args)
    -> TermPtr {
    using Kind = Term::Kind;
    const auto kindIs = [&](std::initializer_list<Kind> kinds) -> TermPtr {
        if (!args[0]) {
            return nullptr;
        }
        for (const auto kind : kinds) {
            if (args[0]->kind == kind) {
                return boolTerm(true);
            }
        }
        return boolTerm(false);
    };
    if (module == "kex_intrinsic_number" && name == "round" && args.size() == 1) {
        return args[0] && args[0]->kind == Kind::Int ? args[0] : nullptr;
    }
    if (module != "erlang") {
        return nullptr;
    }
    if (args.size() == 1) {
        if (name == "is_integer") {
            return kindIs({Kind::Int});
        }
        if (name == "is_float") {
            return kindIs({Kind::Float});
        }
        if (name == "is_number") {
            return kindIs({Kind::Int, Kind::Float});
        }
        if (name == "is_atom") {
            return kindIs({Kind::Atom});
        }
        if (name == "is_binary" || name == "is_bitstring") {
            return kindIs({Kind::Binary});
        }
        if (name == "is_tuple") {
            return kindIs({Kind::Tuple});
        }
        if (name == "is_boolean") {
            return args[0] ? boolTerm(boolOf(args[0]).has_value()) : nullptr;
        }
        if (name == "is_list" || name == "is_map" || name == "is_function" || name == "is_pid") {
            // A known value is none of these: the pass knows no lists, maps,
            // funs or processes.
            return args[0] ? boolTerm(false) : nullptr;
        }
        if (name == "not") {
            const auto b = boolOf(args[0]);
            return b ? boolTerm(!*b) : nullptr;
        }
        if (name == names::kErlangBitNot) {
            return args[0] && args[0]->kind == Kind::Int ? intTerm(~args[0]->integer) : nullptr;
        }
        if (name == "tuple_size") {
            return args[0] && args[0]->kind == Kind::Tuple
                       ? intTerm(static_cast<long>(args[0]->elements.size()))
                       : nullptr;
        }
        if (name == "-") {
            if (!args[0]) {
                return nullptr;
            }
            if (args[0]->kind == Kind::Int) {
                return intTerm(-args[0]->integer);
            }
            return args[0]->kind == Kind::Float ? floatTerm(-args[0]->real) : nullptr;
        }
        return nullptr;
    }
    if (args.size() == 2) {
        if (name == "is_function") {
            // `is_function(F, 0)`, a block's test: a known value is no fun.
            return args[0] ? boolTerm(false) : nullptr;
        }
        const auto& a = args[0];
        const auto& b = args[1];
        if (name == "=:=") {
            return triTerm(exactlyEqual(a, b));
        }
        if (name == "=/=") {
            const auto t = exactlyEqual(a, b);
            return t == Tri::Unknown ? nullptr : boolTerm(t == Tri::No);
        }
        if (name == "==") {
            return triTerm(equalAsNumbers(a, b));
        }
        if (name == "/=") {
            const auto t = equalAsNumbers(a, b);
            return t == Tri::Unknown ? nullptr : boolTerm(t == Tri::No);
        }
        if (name == "<" || name == ">" || name == "=<" || name == ">=") {
            return ordered(name, a, b);
        }
        if (auto bits = bitwise(name, a, b)) {
            return bits;
        }
        if (name == "and" || name == "or") {
            const auto x = boolOf(a);
            const auto y = boolOf(b);
            if (!x || !y) {
                return nullptr;
            }
            return boolTerm(name == "and" ? (*x && *y) : (*x || *y));
        }
        if (name == "+" || name == "-" || name == "*") {
            return arithmetic(name[0], a, b);
        }
        if (name == "div" || name == "rem") {
            return division(name == "rem", a, b);
        }
        if (name == "is_record") {
            if (!a || !b || b->kind != Kind::Atom) {
                return nullptr;
            }
            if (a->kind != Kind::Tuple) {
                return boolTerm(false);
            }
            if (a->elements.empty()) {
                return boolTerm(false);
            }
            return triTerm(exactlyEqual(a->elements[0], b));
        }
        if (name == "element") {
            if (!a || a->kind != Kind::Int || !b || b->kind != Kind::Tuple) {
                return nullptr;
            }
            if (a->integer < 1 || a->integer > static_cast<long>(b->elements.size())) {
                return nullptr;
            }
            return b->elements[a->integer.get_ui() - 1];
        }
        return nullptr;
    }
    if (args.size() == 3 && name == "is_record") {
        const auto& value = args[0];
        if (!value || !args[1] || args[1]->kind != Kind::Atom || !args[2] ||
            args[2]->kind != Kind::Int) {
            return nullptr;
        }
        if (value->kind != Kind::Tuple || value->elements.empty()) {
            return boolTerm(false);
        }
        if (mpz_class(static_cast<long>(value->elements.size())) != args[2]->integer) {
            return boolTerm(false);
        }
        return triTerm(exactlyEqual(value->elements[0], args[1]));
    }
    return nullptr;
}

// ---- What cannot fail -------------------------------------------------------

// Erlang's functions that answer from their arguments and, on the values a
// checked program passes them, cannot fail. A `Map` is an Erlang map, so the
// `maps` functions that read or rebuild one cannot fail on it either: with
// them `Map.get` (`kex_intrinsic_map:get`, a `case` on `maps:find`) inlines
// into a program as the case it is.
auto pureBif(const Call& call) -> bool {
    if (call.module == names::kErlangMapsModule) {
        static const std::set<std::pair<std::string, int>> maps = {
            {"find", 2},  {"is_key", 2}, {"get", 3},  {"put", 3},    {"remove", 2},
            {"merge", 2}, {"size", 1},   {"keys", 1}, {"values", 1},
        };
        return maps.contains({call.name, call.arity});
    }
    if (call.module != names::kErlangBifModule) {
        return false;
    }
    static const std::set<std::string> plain = {
        "is_integer", "is_float",   "is_number", "is_atom", "is_binary",   "is_bitstring",
        "is_tuple",   "is_boolean", "is_list",   "is_map",  "is_function", "is_pid",
        "is_record",  "=:=",        "=/=",       "==",      "/=",          "<",
        ">",          "=<",         ">=",        "not",     "and",         "or",
        "tuple_size", "element",
    };
    static const std::set<std::string> bitwise = {
        names::kErlangBitAnd, names::kErlangBitOr, names::kErlangBitXor, names::kErlangBitNot};
    if (call.name == names::kErlangShiftLeft || call.name == names::kErlangShiftRight) {
        return call.args.size() == 2 && literalBitPosition(call.args[1]);
    }
    return plain.contains(call.name) || bitwise.contains(call.name);
}

auto isNonzeroIntLit(const ExprPtr& e) -> bool {
    const auto* l = e ? std::get_if<Lit>(&e->node) : nullptr;
    return l && l->kind == LitKind::Int && isDecimal(l->text) && mpz_class(l->text, 10) != 0;
}

// An integer literal other than zero, of either sign.
auto isNonzeroSignedIntLit(const ExprPtr& e) -> bool {
    const auto* l = e ? std::get_if<Lit>(&e->node) : nullptr;
    if (!l || l->kind != LitKind::Int || l->text.empty()) {
        return false;
    }
    mpz_class value;
    return value.set_str(l->text, 10) == 0 && value != 0;
}

auto isZeroLit(const ExprPtr& e) -> bool {
    const auto* l = e ? std::get_if<Lit>(&e->node) : nullptr;
    return l && l->kind == LitKind::Int && isDecimal(l->text) && mpz_class(l->text, 10) == 0;
}

// Whether every read of `name` in `e` compares it with zero (`== 0`,
// `!= 0`), so that only whether it is zero matters.
auto onlyComparedWithZero(const Expr& e, const std::string& name) -> bool {
    if (const auto* v = std::get_if<Var>(&e.node)) {
        return v->name != name;
    }
    if (const auto* i = std::get_if<Intrinsic>(&e.node);
        i && (i->op == Op::Eq || i->op == Op::Neq) && i->args.size() == 2) {
        for (std::size_t k = 0; k < 2; k++) {
            const auto* v = i->args[k] ? std::get_if<Var>(&i->args[k]->node) : nullptr;
            if (v && v->name == name && isZeroLit(i->args[1 - k])) {
                return true;
            }
        }
    }
    bool only = true;
    forEachChild(
        e, [&](const ExprPtr& c) { only = only && (!c || onlyComparedWithZero(*c, name)); });
    return only;
}

auto irrefutable(const MatchClause& clause) -> bool {
    if (clause.guard && *clause.guard) {
        return false;
    }
    for (const auto& p : clause.patterns) {
        if (!p || (p->kind != PatKind::Var && p->kind != PatKind::Wild)) {
            return false;
        }
    }
    return true;
}

auto irrefutablePattern(const Pattern& p) -> bool {
    return p.kind == PatKind::Var || p.kind == PatKind::Wild;
}

// Whether the first `count` clauses of `m` take every value its one subject
// can hold: the last takes anything, or together they take `[]` and `[_|_]`
// (a List) or `true` and `false` (a Bool), which the checker proved the
// subject is. Variant tags are left out, two types can share one, but for
// `Just(_)` and `None`, or `Ok(_)` and `Error(_)`: no type but the prelude's
// Optional and Result may declare those (KEXET-0580).
auto exhaustive(const Match& m, std::size_t count) -> bool {
    if (count == 0 || count > m.clauses.size()) {
        return false;
    }
    if (irrefutable(m.clauses[count - 1])) {
        return true;
    }
    // The one subject the clauses tell apart: every other one each clause
    // takes whole (`or`'s receiver beside its default).
    std::optional<std::size_t> column;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& patterns = m.clauses[i].patterns;
        if (patterns.size() != m.subjects.size()) {
            return false;
        }
        for (std::size_t k = 0; k < patterns.size(); ++k) {
            if (patterns[k] && irrefutablePattern(*patterns[k])) {
                continue;
            }
            if (column && *column != k) {
                return false;
            }
            column = k;
        }
    }
    if (!column) {
        return false;
    }
    bool empty = false;
    bool nonEmpty = false;
    bool yes = false;
    bool no = false;
    std::set<std::string> tags;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& clause = m.clauses[i];
        if (clause.guard && *clause.guard) {
            continue;
        }
        const auto& p = clause.patterns.at(*column);
        if (!p) {
            continue;
        }
        if (p->kind == PatKind::List && !p->ofString) {
            if (p->args.empty() && !p->rest) {
                empty = true;
            } else if (
                p->args.size() == 1 && irrefutablePattern(*p->args[0]) && p->rest &&
                irrefutablePattern(*p->rest)) {
                nonEmpty = true;
            }
        } else if (p->kind == PatKind::Lit && p->litKind == LitKind::Bool) {
            (p->litBool ? yes : no) = true;
        } else if (p->kind == PatKind::Lit && p->litKind == LitKind::Atom) {
            tags.insert(p->litText);
        } else if (
            p->kind == PatKind::Construct && std::ranges::all_of(p->args, [](const PatternPtr& a) {
                return a && irrefutablePattern(*a);
            })) {
            tags.insert(p->tag + "/" + std::to_string(p->args.size()));
        }
    }
    const auto takes = [&](const std::string& tag, std::size_t size) {
        return tags.contains(tag + "/" + std::to_string(size)) || (size == 0 && tags.contains(tag));
    };
    return (empty && nonEmpty) || (yes && no) ||
           (takes(names::kJustConstructor, 1) && takes(names::kNoneConstructor, 0)) ||
           (takes(names::kOkConstructor, 1) && takes(names::kErrorConstructor, 1));
}

// A clause body that only raises: the fallback a match keeps for the values
// no clause before it takes.
auto raisesOnly(const Expr& e) -> bool {
    if (isMismatch(e)) {
        return true;
    }
    const auto* call = std::get_if<Call>(&e.node);
    return call && call->module == names::kErlangBifModule && call->name == names::kErlangError;
}

// How many of `m`'s clauses can run: all, but a raising fallback after
// clauses that already take every value. 0 when no number of them is
// exhaustive.
auto reachableClauses(const Match& m) -> std::size_t {
    const auto n = m.clauses.size();
    if (n > 1 && irrefutable(m.clauses.back()) && m.clauses.back().body &&
        raisesOnly(*m.clauses.back().body) && exhaustive(m, n - 1)) {
        return n - 1;
    }
    return exhaustive(m, n) ? n : 0;
}

// What `pure` lets an expression do.
enum class Effects {
    None,
    // Read and write what Erlang keeps outside the process
    // (names::isErlangStateModule), and fail as that does.
    State,
};

// Whether evaluating `e` can neither fail nor have an effect, but for those
// `effects` allows.
auto pure(const Expr& e, Effects effects = Effects::None) -> bool {
    return std::visit(
        [&](const auto& n) -> bool {
            using T = std::decay_t<decltype(n)>;
            const auto allPure = [&] {
                return !anyChild(e, [&](const ExprPtr& c) { return !pure(*c, effects); });
            };
            if constexpr (std::is_same_v<T, Lit> || std::is_same_v<T, Var>) {
                return true;
            } else if constexpr (
                std::is_same_v<T, Construct> || std::is_same_v<T, MakeTuple> ||
                std::is_same_v<T, MakeList> || std::is_same_v<T, FieldGet> ||
                std::is_same_v<T, Let> || std::is_same_v<T, Seq>) {
                return allPure();
            } else if constexpr (std::is_same_v<T, Lambda>) {
                return true;
            } else if constexpr (std::is_same_v<T, Intrinsic>) {
                if (!n.overflowSite.empty()) {
                    return false;
                }
                switch (n.op) {
                    case Op::Add:
                    case Op::Sub:
                    case Op::Mul:
                    case Op::Neg:
                    case Op::Eq:
                    case Op::Neq:
                    case Op::Lt:
                    case Op::Gt:
                    case Op::Lte:
                    case Op::Gte:
                    case Op::And:
                    case Op::Or:
                    case Op::Not:
                    case Op::Join: return allPure();
                    case Op::Quot:
                    case Op::Mod:
                        return n.args.size() == 2 && isNonzeroIntLit(n.args[1]) && allPure();
                    default: return false;
                }
            } else if constexpr (std::is_same_v<T, Call>) {
                return (pureBif(n) ||
                        (effects == Effects::State && names::isErlangStateModule(n.module))) &&
                       allPure();
            } else if constexpr (std::is_same_v<T, Match>) {
                if (n.guards == GuardExpansion::Rescue) {
                    return false;
                }
                const auto reachable = reachableClauses(n);
                if (reachable == 0) {
                    return false;
                }
                for (const auto& s : n.subjects) {
                    if (!s || !pure(*s, effects)) {
                        return false;
                    }
                }
                for (std::size_t i = 0; i < reachable; ++i) {
                    const auto& clause = n.clauses[i];
                    if ((clause.guard && *clause.guard && !pure(**clause.guard)) || !clause.body ||
                        !pure(*clause.body, effects)) {
                        return false;
                    }
                }
                return true;
            } else {
                return false;
            }
        },
        e.node);
}

auto sizeOf(const Expr& e) -> std::size_t {
    std::size_t n = 1;
    forEachChild(e, [&](const ExprPtr& c) {
        if (c) {
            n += sizeOf(*c);
        }
    });
    return n;
}

// Whether `e` holds something that belongs to the function it is written
// in, and so cannot move into another.
auto ownsItsFunction(const Expr& e) -> bool {
    if (std::holds_alternative<Return>(e.node) || std::holds_alternative<TryThrow>(e.node) ||
        std::holds_alternative<TryCatch>(e.node) || std::holds_alternative<Receive>(e.node) ||
        std::holds_alternative<LetRec>(e.node)) {
        return true;
    }
    return anyChild(e, [](const ExprPtr& c) { return ownsItsFunction(*c); });
}

// Whether `e` holds something that belongs to its function other than a
// `return` in tail position, which is only the function's value.
auto ownsBeyondTail(const Expr& e) -> bool {
    if (const auto* r = std::get_if<Return>(&e.node)) {
        return r->value && ownsItsFunction(*r->value);
    }
    if (const auto* let = std::get_if<Let>(&e.node)) {
        return ownsItsFunction(*let->value) || ownsBeyondTail(*let->body);
    }
    if (const auto* m = std::get_if<Match>(&e.node)) {
        for (const auto& subject : m->subjects) {
            if (subject && ownsItsFunction(*subject)) {
                return true;
            }
        }
        for (const auto& c : m->clauses) {
            if ((c.guard && *c.guard && ownsItsFunction(**c.guard)) ||
                (c.body && ownsBeyondTail(*c.body))) {
                return true;
            }
        }
        return false;
    }
    if (const auto* seq = std::get_if<Seq>(&e.node)) {
        for (std::size_t i = 0; i < seq->exprs.size(); ++i) {
            const auto& x = seq->exprs[i];
            if (x && (i + 1 == seq->exprs.size() ? ownsBeyondTail(*x) : ownsItsFunction(*x))) {
                return true;
            }
        }
        return false;
    }
    return ownsItsFunction(e);
}

// Each `return` in tail position of `e` replaced by its value.
auto stripTailReturns(ExprPtr& e) -> void {
    if (!e) {
        return;
    }
    if (auto* r = std::get_if<Return>(&e->node)) {
        auto value = std::move(r->value);
        e = std::move(value);
        stripTailReturns(e);
    } else if (auto* let = std::get_if<Let>(&e->node)) {
        stripTailReturns(let->body);
    } else if (auto* m = std::get_if<Match>(&e->node)) {
        for (auto& c : m->clauses) {
            stripTailReturns(c.body);
        }
    } else if (auto* seq = std::get_if<Seq>(&e->node); seq && !seq->exprs.empty()) {
        stripTailReturns(seq->exprs.back());
    }
}

constexpr std::size_t kMaxCalleeSize = 160;
constexpr std::size_t kMaxInlinedSize = 40;
// What folding a match on a match may copy of the outer one's arms, in all.
constexpr std::size_t kMaxCopiedArms = 24;
constexpr int kMaxDepth = 8;
constexpr std::size_t kBudgetPerFunction = 20000;
// A longer string literal is not copied into each place that reads it.
constexpr std::size_t kMaxCopiedString = 64;

// Whether `e` calls something, so is not a value written out.
auto worksOut(const Expr& e) -> bool {
    return std::holds_alternative<Call>(e.node) || std::holds_alternative<CallIndirect>(e.node) ||
           std::holds_alternative<LetRec>(e.node) ||
           anyChild(e, [](const ExprPtr& c) { return worksOut(*c); });
}

// Whether `e` holds a string too long to copy into another module.
auto holdsLongString(const Expr& e) -> bool {
    const auto* l = std::get_if<Lit>(&e.node);
    return (l && l->kind == LitKind::String && l->text.size() > kMaxCopiedString) ||
           anyChild(e, [](const ExprPtr& c) { return holdsLongString(*c); });
}

auto inlinable(const FunDef& fn) -> bool {
    std::size_t size = 0;
    for (const auto& clause : fn.clauses) {
        if (!clause.body || ownsBeyondTail(*clause.body)) {
            return false;
        }
        size += sizeOf(*clause.body);
        if (clause.guard && *clause.guard) {
            if (ownsItsFunction(**clause.guard)) {
                return false;
            }
            size += sizeOf(**clause.guard);
        }
        if (clause.params.size() != static_cast<std::size_t>(fn.arity)) {
            return false;
        }
    }
    return !fn.clauses.empty() && size <= kMaxCalleeSize;
}

// How often each name is read in `e`. A name bound in two places is counted
// for both: too many reads only keep a binding.
auto countReads(const Expr& e, std::map<std::string, int>& reads) -> void {
    if (const auto* v = std::get_if<Var>(&e.node)) {
        ++reads[v->name];
    }
    forEachChild(e, [&](const ExprPtr& c) {
        if (c) {
            countReads(*c, reads);
        }
    });
}

auto forgetReads(const Expr& e, std::map<std::string, int>& reads) -> void {
    std::map<std::string, int> gone;
    countReads(e, gone);
    for (const auto& [name, n] : gone) {
        reads[name] -= n;
    }
}

// Drops each `let` nothing reads whose value cannot fail, innermost first,
// so a value read only by a dropped one goes too.
auto sweep(ExprPtr& e, std::map<std::string, int>& reads) -> void {
    if (!e) {
        return;
    }
    if (auto* let = std::get_if<Let>(&e->node)) {
        sweep(let->body, reads);
        if (reads[let->name] <= 0 && pure(*let->value)) {
            forgetReads(*let->value, reads);
            auto body = std::move(let->body);
            e = std::move(body);
            return;
        }
        sweep(let->value, reads);
        return;
    }
    forEachChild(*e, [&](ExprPtr& c) { sweep(c, reads); });
}

auto sweepDeadLets(ExprPtr& e) -> void {
    if (!e) {
        return;
    }
    std::map<std::string, int> reads;
    countReads(*e, reads);
    sweep(e, reads);
}

// ---- The standard library's functions ---------------------------------------

auto inlineRegistry() -> ForeignFunctionSource& {
    static ForeignFunctionSource source;
    return source;
}

auto programModules() -> std::set<std::string>& {
    static std::set<std::string> roots;
    return roots;
}

auto compiledByProgram(const std::string& module) -> bool {
    return std::ranges::any_of(programModules(), [&](const std::string& root) {
        return module == root || (module.starts_with(root) && module.size() > root.size() &&
                                  module[root.size()] == '.');
    });
}

// The small functions of the program's units already built, below the one
// being built.
auto programRegistry() -> ForeignFunctionSource& {
    static ForeignFunctionSource source;
    return source;
}

using FunctionIndex = std::map<std::pair<std::string, int>, const FunDef*>;

// The functions of `mod` a call in it, or in another module of its unit, may
// inline.
auto inlinableIndex(const Module& mod) -> FunctionIndex {
    std::map<std::pair<std::string, int>, int> defined;
    for (const auto& fn : mod.functions) {
        ++defined[{fn.name, fn.arity}];
    }
    FunctionIndex index;
    for (const auto& fn : mod.functions) {
        if (defined[{fn.name, fn.arity}] == 1 && inlinable(fn)) {
            index[{fn.name, fn.arity}] = &fn;
        }
    }
    return index;
}

// Those of the modules of the unit being built, by module name.
auto unitModules() -> std::map<std::string, FunctionIndex>& {
    static std::map<std::string, FunctionIndex> modules;
    return modules;
}

auto callsIntoProgram(const Expr& e) -> bool {
    if (const auto* call = std::get_if<Call>(&e.node);
        call && !call->module.empty() && compiledByProgram(call->module)) {
        return true;
    }
    bool calls = false;
    forEachChild(
        e, [&](const ExprPtr& child) { calls = calls || (child && callsIntoProgram(*child)); });
    return calls;
}

auto foreignFunction(const std::string& module, const std::string& name, int arity)
    -> const FunDef* {
    if (const auto own = unitModules().find(module); own != unitModules().end()) {
        const auto found = own->second.find({name, arity});
        return found == own->second.end() ? nullptr : found->second;
    }
    if (const auto* fn = programRegistry().find(module, name, arity)) {
        return fn;
    }
    if (compiledByProgram(module)) {
        return nullptr;
    }
    const auto* fn = inlineRegistry().find(module, name, arity);
    if (!fn || programModules().empty()) {
        return fn;
    }
    const auto reachesProgram = std::ranges::any_of(fn->clauses, [](const FunClause& clause) {
        return (clause.guard && *clause.guard && callsIntoProgram(**clause.guard)) ||
               callsIntoProgram(*clause.body);
    });
    return reachesProgram ? nullptr : fn;
}

// Every local call in `e` goes to `module`: code copied out of it.
auto redirectLocalCalls(Expr& e, const std::string& module) -> void {
    if (auto* call = std::get_if<Call>(&e.node); call && call->module.empty()) {
        call->module = module;
    }
    forEachChild(e, [&](ExprPtr& c) {
        if (c) {
            redirectLocalCalls(*c, module);
        }
    });
}

// ---- The pass -------------------------------------------------------------

class Simplifier {
public:
    explicit Simplifier(Module& mod) : m_mod(mod), m_local(inlinableIndex(mod)) {}

    auto run() -> void {
        for (auto& fn : m_mod.functions) {
            m_budget = kBudgetPerFunction;
            m_inProgress.clear();
            m_inProgress.insert({"", fn.name, fn.arity});
            for (auto& clause : fn.clauses) {
                std::vector<std::string> bound;
                for (const auto& p : clause.params) {
                    if (p) {
                        bindPatternNames(*p, bound);
                    }
                }
                if (clause.guard && *clause.guard) {
                    simplify(*clause.guard);
                }
                simplify(clause.body);
                sweepDeadLets(clause.body);
                unbindAll(bound);
            }
        }
    }

private:
    // One binding of a name: what it stands for, if the pass knows.
    struct Binding {
        int id = 0;
        // A literal or another variable to read instead (copy propagation).
        ExprPtr alias;
        int aliasOf = 0; // the binding id `alias` (a variable) named
        // The record built under this name.
        const Construct* shape = nullptr;
        // The block bound to this name, and the variables it reads from
        // around it, each with the binding it read (appliedBlock).
        const Lambda* block = nullptr;
        std::vector<std::pair<std::string, int>> blockReads;
        std::vector<std::pair<std::string, int>> shapeReads; // its variables' bindings
        // What the checker proved this is: its kind, or the record it is,
        // its fields unknown (Proven).
        Proven proven;
        int reads = 0;
    };

    Module& m_mod;
    FunctionIndex m_local;
    std::map<std::string, std::vector<Binding>> m_scope;
    std::set<std::tuple<std::string, std::string, int>> m_inProgress;
    int m_nextId = 1;
    int m_depth = 0;
    std::size_t m_budget = 0;
    int m_copies = 0;
    std::set<std::pair<std::string, int>> m_loops;

    auto bind(const std::string& name) -> Binding& {
        auto& stack = m_scope[name];
        stack.push_back(Binding{});
        stack.back().id = m_nextId++;
        return stack.back();
    }

    auto unbind(const std::string& name) -> Binding {
        auto& stack = m_scope[name];
        auto out = std::move(stack.back());
        stack.pop_back();
        return out;
    }

    auto unbindAll(const std::vector<std::string>& names) -> void {
        for (auto it = names.rbegin(); it != names.rend(); ++it) {
            unbind(*it);
        }
    }

    auto current(const std::string& name) -> Binding* {
        const auto found = m_scope.find(name);
        if (found == m_scope.end() || found->second.empty()) {
            return nullptr;
        }
        return &found->second.back();
    }

    // Whether `name` still means binding `id` here.
    auto stillBound(const std::string& name, int id) -> bool {
        const auto* b = current(name);
        return id == 0 ? b == nullptr : b && b->id == id;
    }

    auto idOf(const std::string& name) -> int {
        const auto* b = current(name);
        return b ? b->id : 0;
    }

    auto bindPatternNames(const Pattern& p, std::vector<std::string>& bound) -> void {
        std::set<std::string> names;
        bindPattern(p, names);
        if (!p.alias.empty()) {
            names.insert(p.alias);
        }
        for (const auto& name : names) {
            bind(name);
            bound.push_back(name);
        }
        noteProven(p);
    }

    // What the checker proved of what `b` is bound to.
    static auto prove(Binding& b, const Proven& proven) -> void {
        if (proven.kind != ValueKind::Unknown) {
            b.proven.kind = proven.kind;
        } else if (!proven.record.empty() && proven.recordSize > 0 && !b.shape) {
            b.proven.record = proven.record;
            b.proven.recordSize = proven.recordSize;
        }
    }

    // The same for each variable of `p`, just bound.
    auto noteProven(const Pattern& p) -> void {
        if (p.kind == PatKind::Var) {
            if (auto* b = current(p.name)) {
                prove(*b, p.proven);
            }
        }
        for (const auto& a : p.args) {
            if (a) {
                noteProven(*a);
            }
        }
        if (p.rest) {
            noteProven(*p.rest);
        }
    }

    // The atomic expression a shape's element is, if its variables still
    // mean what they did.
    auto shapeElement(const Binding& b, std::size_t index) -> const ExprPtr* {
        if (!b.shape || index >= b.shape->args.size()) {
            return nullptr;
        }
        for (const auto& [name, id] : b.shapeReads) {
            if (!stillBound(name, id)) {
                return nullptr;
            }
        }
        return &b.shape->args[index];
    }

    auto termOf(const Expr& e, int depth = 0) -> TermPtr {
        if (const auto* l = std::get_if<Lit>(&e.node)) {
            return termOfLit(*l);
        }
        const auto* v = std::get_if<Var>(&e.node);
        if (!v || depth > 4) {
            return nullptr;
        }
        const auto* b = current(v->name);
        if (b && !b->shape && !b->proven.record.empty()) {
            auto t = std::make_shared<Term>();
            t->kind = Term::Kind::Tuple;
            t->elements.resize(static_cast<std::size_t>(b->proven.recordSize));
            t->elements[0] = atomTerm(b->proven.record);
            return t;
        }
        if (!b || !b->shape) {
            return nullptr;
        }
        auto t = std::make_shared<Term>();
        t->kind = Term::Kind::Tuple;
        t->elements.push_back(atomTerm(b->shape->tag));
        for (std::size_t i = 0; i < b->shape->args.size(); ++i) {
            const auto* element = shapeElement(*b, i);
            t->elements.push_back(element && *element ? termOf(**element, depth + 1) : nullptr);
        }
        return t;
    }

    auto replaceWith(ExprPtr& e, ExprPtr with) -> void {
        e = std::move(with);
    }

    auto simplify(ExprPtr& e) -> void {
        if (!e) {
            return;
        }
        std::visit([&](auto& n) { visit(e, n); }, e->node);
    }

    auto visit(ExprPtr&, Lit&) -> void {}

    auto visit(ExprPtr& e, Var& v) -> void {
        auto* b = current(v.name);
        if (!b) {
            return;
        }
        if (b->alias) {
            const auto* target = std::get_if<Var>(&b->alias->node);
            if (!target || stillBound(target->name, b->aliasOf)) {
                replaceWith(e, cloneExpr(*b->alias));
                if (target) {
                    if (auto* t = current(std::get<Var>(e->node).name)) {
                        ++t->reads;
                    }
                }
                return;
            }
        }
        ++b->reads;
    }

    // `n.modulo(k) == 0`: the floored modulo is zero for exactly the
    // integers the remainder is, so with k a literal other than zero, which
    // cannot fail, `rem` alone answers. `even?` is this. Tried on the let as
    // written, before its call is inlined (the prelude's Integer `modulo` or
    // the runtime's, never the dispatcher, which a Float may reach), and
    // again once its value is simplified, when a nested let has moved out.
    auto remainderTest(Let& let) -> void {
        auto* call = std::get_if<Call>(&let.value->node);
        if (!call || call->args.size() != 2) {
            return;
        }
        // A divisor bound to a literal (`-3`) is that literal.
        simplify(call->args[1]);
        if (((call->module == "kex_intrinsic_integer" && call->name == "modulo") ||
             (call->module == "kex_prelude" && call->name == "modulo/Integer")) &&
            isNonzeroSignedIntLit(call->args[1]) && onlyComparedWithZero(*let.body, let.name)) {
            Intrinsic remainder{};
            remainder.op = Op::Mod;
            remainder.args.push_back(std::move(call->args[0]));
            remainder.args.push_back(std::move(call->args[1]));
            let.value = exprOf(std::move(remainder));
        }
    }

    auto visit(ExprPtr& e, Let& let) -> void {
        remainderTest(let);
        simplify(let.value);
        // `let x = (let y = a in b) in c` is `let y = a in let x = b in c`.
        // `c` can read no `y` of its own when no `y` is bound around it.
        if (auto* inner = std::get_if<Let>(&let.value->node);
            inner && inner->name != let.name && !current(inner->name)) {
            auto innerName = inner->name;
            auto innerValue = std::move(inner->value);
            auto innerBody = std::move(inner->body);
            auto outer = exprOf(Let{let.name, std::move(innerBody), std::move(let.body)});
            e = exprOf(Let{innerName, std::move(innerValue), std::move(outer)});
            // Both values are simplified already; the inner let's body (the
            // outer let) is simplified again, which changes nothing in it.
        }
        visitLetBody(e);
    }

    auto visitLetBody(ExprPtr& e) -> void {
        auto& let = std::get<Let>(e->node);
        remainderTest(let);
        const auto valueId = [&]() {
            const auto* v = std::get_if<Var>(&let.value->node);
            return v ? idOf(v->name) : 0;
        }();
        auto& b = bind(let.name);
        prove(b, let.proven);
        if (auto* l = std::get_if<Lit>(&let.value->node);
            l && (l->kind != LitKind::String || l->text.size() <= kMaxCopiedString)) {
            b.alias = exprOf(*l);
        } else if (auto* v = std::get_if<Var>(&let.value->node); v && v->name != let.name) {
            b.alias = exprOf(*v);
            b.aliasOf = valueId;
        } else if (const auto* block = std::get_if<Lambda>(&let.value->node)) {
            b.block = block;
            b.blockReads = freeReads(*block);
        } else if (auto* c = std::get_if<Construct>(&let.value->node)) {
            if (c->args.empty()) {
                b.alias = lit(LitKind::Atom, c->tag);
            } else {
                b.shape = c;
                for (const auto& a : c->args) {
                    if (const auto* av = a ? std::get_if<Var>(&a->node) : nullptr) {
                        b.shapeReads.emplace_back(av->name, idOf(av->name));
                    }
                }
            }
        }
        simplify(let.body);
        const auto done = unbind(let.name);
        if (done.reads == 0 && pure(*let.value)) {
            auto body = std::move(let.body);
            e = std::move(body);
            return;
        }
        if (comparedInArms(e)) {
            simplify(e);
        }
    }

    auto visit(ExprPtr&, Seq& s) -> void {
        for (auto& x : s.exprs) {
            simplify(x);
        }
    }

    auto visit(ExprPtr& e, Intrinsic& in) -> void {
        for (auto& a : in.args) {
            simplify(a);
        }
        if (in.op == Op::Join) {
            std::string joined;
            for (const auto& a : in.args) {
                const auto* l = a ? std::get_if<Lit>(&a->node) : nullptr;
                if (!l || l->kind != LitKind::String) {
                    return;
                }
                joined += l->text;
            }
            replaceWith(e, lit(LitKind::String, joined));
            return;
        }
        const auto* name = intrinsicCall(in.op);
        if (!name) {
            return;
        }
        std::vector<TermPtr> args;
        for (const auto& a : in.args) {
            auto t = a ? termOf(*a) : nullptr;
            if (!t) {
                return;
            }
            args.push_back(std::move(t));
        }
        if (auto folded = evalCall("erlang", name, args)) {
            if (auto l = litOf(*folded)) {
                replaceWith(e, std::move(l));
            }
        }
    }

    auto visit(ExprPtr& e, Call& call) -> void {
        for (auto& a : call.args) {
            simplify(a);
        }
        // A field of a record built here.
        if (call.module == "erlang" && call.name == "element" && call.args.size() == 2) {
            if (auto field = elementOf(*call.args[1], *call.args[0])) {
                replaceWith(e, std::move(field));
                simplify(e);
                return;
            }
        }
        // A runtime call with a simplified lowering (passes/call_rewrites.hxx).
        if (auto rewrite = findCallRewrite(call.module, call.name, call.args.size())) {
            CallRewriteContext context{[this](const std::string& base) {
                return base + "@m" + std::to_string(++m_copies);
            }};
            if (auto rewritten = rewrite(call, context)) {
                replaceWith(e, std::move(rewritten));
                simplify(e);
                return;
            }
        }
        // A type test of a variable the checker proved the kind of.
        if (call.module == names::kErlangBifModule && call.args.size() == 1 &&
            isTypeTest(call.name)) {
            if (const auto* v = std::get_if<Var>(&call.args[0]->node)) {
                if (const auto* b = current(v->name)) {
                    if (const auto answer = typeTestAnswer(call.name, b->proven.kind)) {
                        replaceWith(e, litBool(*answer));
                        return;
                    }
                }
            }
        }
        std::vector<TermPtr> args;
        for (const auto& a : call.args) {
            args.push_back(a ? termOf(*a) : nullptr);
        }
        // A type test needs only the kind of its argument.
        if (auto folded = evalCall(call.module, call.name, args)) {
            if (auto l = litOf(*folded)) {
                replaceWith(e, std::move(l));
                return;
            }
        }
        tryInline(e);
    }

    auto elementOf(const Expr& record, const Expr& position) -> ExprPtr {
        const auto* v = std::get_if<Var>(&record.node);
        const auto* p = std::get_if<Lit>(&position.node);
        if (!v || !p || p->kind != LitKind::Int || !isDecimal(p->text)) {
            return nullptr;
        }
        const auto* b = current(v->name);
        if (!b || !b->shape) {
            return nullptr;
        }
        const long index = std::stol(p->text);
        if (index == 1) {
            return lit(LitKind::Atom, b->shape->tag);
        }
        if (index < 2) {
            return nullptr;
        }
        const auto* element = shapeElement(*b, static_cast<std::size_t>(index - 2));
        return element && *element ? cloneExpr(**element) : nullptr;
    }

    auto visit(ExprPtr& e, FieldGet& get) -> void {
        simplify(get.record);
        auto position = lit(LitKind::Int, std::to_string(get.position));
        if (auto field = elementOf(*get.record, *position)) {
            replaceWith(e, std::move(field));
            simplify(e);
        }
    }

    auto visit(ExprPtr& e, CallIndirect& call) -> void {
        for (auto& a : call.args) {
            simplify(a);
        }
        if (auto applied = appliedBlock(call)) {
            replaceWith(e, std::move(applied));
            simplify(e);
            return;
        }
        simplify(call.callee);
    }

    // The variables `block` reads from around it, each with the binding it
    // reads now.
    auto freeReads(const Lambda& block) -> std::vector<std::pair<std::string, int>> {
        std::set<std::string> free;
        collectFree(*block.body, {block.params.begin(), block.params.end()}, free);
        std::vector<std::pair<std::string, int>> reads;
        for (const auto& name : free) {
            reads.emplace_back(name, idOf(name));
        }
        return reads;
    }

    // A fault from a library call in `e` that names no place of its own (the
    // call `~Math.sqrt` makes) names `site`, the application it is written
    // in place of. One the program wrote keeps its own, and so does a call
    // of the program's own functions, as with a forwarded call.
    static auto placeUnplaced(Expr& e, const std::string& site) -> void {
        if (auto* c = std::get_if<Call>(&e.node); c && !c->module.empty() && c->faultSite.empty()) {
            c->faultSite = site;
        }
        forEachChild(e, [&](ExprPtr& c) {
            if (c) {
                placeUnplaced(*c, site);
            }
        });
    }

    // `f(a)`, where `f` is a block the pass can see (`{ |x| x * 2 }`, or a
    // name bound to one whose variables still mean what they did): the
    // block's body, its parameters bound to the arguments, in place of a
    // closure made and called. Only for as many arguments as it takes (other
    // counts apply it partly, at run time), a body that leaves by no early
    // `return` (which would leave this function instead), and one small
    // enough to copy.
    auto appliedBlock(const CallIndirect& call) -> ExprPtr {
        const Lambda* block = std::get_if<Lambda>(&call.callee->node);
        if (const auto* v = std::get_if<Var>(&call.callee->node)) {
            const auto* b = current(v->name);
            if (b && b->aliasOf) {
                const auto* target = std::get_if<Var>(&b->alias->node);
                b = target && idOf(target->name) == b->aliasOf ? current(target->name) : nullptr;
            }
            if (!b || !b->block) {
                return nullptr;
            }
            for (const auto& [name, id] : b->blockReads) {
                if (idOf(name) != id) {
                    return nullptr;
                }
            }
            block = b->block;
        }
        if (!block || block->params.size() != call.args.size() || returnsEarly(*block->body) ||
            sizeOf(*block->body) > kMaxInlinedSize) {
            return nullptr;
        }
        // Each name the copy binds is new; those it reads from around it
        // stay.
        const auto suffix = "@a" + std::to_string(++m_copies);
        std::set<std::string> free;
        collectFree(*block->body, {block->params.begin(), block->params.end()}, free);
        const Rename rename = [&](const std::string& n) {
            return free.contains(n) ? n : n + suffix;
        };
        auto out = cloneExpr(*block->body, rename);
        if (!call.faultSite.empty()) {
            placeUnplaced(*out, call.faultSite);
        }
        for (std::size_t i = block->params.size(); i-- > 0;) {
            out = exprOf(
                Let{rename(block->params[i]), cloneExpr(*call.args[i]), std::move(out),
                    i < block->proven.size() ? block->proven[i] : Proven{}});
        }
        return out;
    }

    auto visit(ExprPtr&, Construct& c) -> void {
        for (auto& a : c.args) {
            simplify(a);
        }
    }

    auto visit(ExprPtr&, MakeTuple& t) -> void {
        for (auto& a : t.elements) {
            simplify(a);
        }
    }

    auto visit(ExprPtr&, MakeList& l) -> void {
        for (auto& a : l.elements) {
            simplify(a);
        }
        if (l.rest) {
            simplify(*l.rest);
        }
    }

    auto visit(ExprPtr&, Lambda& l) -> void {
        std::vector<std::string> bound;
        for (std::size_t i = 0; i < l.params.size(); ++i) {
            auto& b = bind(l.params[i]);
            if (i < l.proven.size()) {
                prove(b, l.proven[i]);
            }
            bound.push_back(l.params[i]);
        }
        simplify(l.body);
        unbindAll(bound);
    }

    auto visit(ExprPtr&, Return& r) -> void {
        simplify(r.value);
    }

    auto visit(ExprPtr&, TryThrow& t) -> void {
        simplify(t.error);
    }

    auto visit(ExprPtr&, TryCatch& t) -> void {
        simplify(t.body);
        visitClauses(t.clauses);
    }

    auto visit(ExprPtr&, LetRec& r) -> void {
        // A call of the loop names it, not a function of the module.
        m_loops.insert({r.name, static_cast<int>(r.params.size())});
        std::vector<std::string> bound;
        for (const auto& p : r.params) {
            bind(p);
            bound.push_back(p);
        }
        simplify(r.funBody);
        unbindAll(bound);
        simplify(r.contBody);
    }

    auto visit(ExprPtr&, Receive& r) -> void {
        for (auto& c : r.clauses) {
            std::vector<std::string> bound;
            if (r.senderVar) {
                bind(*r.senderVar);
                bound.push_back(*r.senderVar);
            }
            if (c.pattern) {
                bindPatternNames(*c.pattern, bound);
            }
            if (c.guard) {
                simplify(*c.guard);
            }
            simplify(c.body);
            unbindAll(bound);
        }
        if (r.timeout) {
            simplify(*r.timeout);
        }
        if (r.afterBody) {
            simplify(*r.afterBody);
        }
    }

    auto visitClauses(std::vector<MatchClause>& clauses) -> void {
        for (auto& c : clauses) {
            std::vector<std::string> bound;
            for (const auto& p : c.patterns) {
                if (p) {
                    bindPatternNames(*p, bound);
                }
            }
            if (c.guard && *c.guard) {
                simplify(*c.guard);
            }
            simplify(c.body);
            unbindAll(bound);
        }
    }

    // What a pattern binds, when it takes the value: each name and the
    // atomic expression it is.
    using Bindings = std::vector<std::pair<std::string, ExprPtr>>;

    auto matches(const Pattern& p, const Expr& subject, Bindings& out) -> Tri {
        const auto result = matchesShape(p, subject, out);
        if (result == Tri::Yes && !p.alias.empty()) {
            out.emplace_back(p.alias, cloneExpr(subject));
        }
        return result;
    }

    auto matchesShape(const Pattern& p, const Expr& subject, Bindings& out) -> Tri {
        switch (p.kind) {
            case PatKind::Wild: return Tri::Yes;
            case PatKind::Var: out.emplace_back(p.name, cloneExpr(subject)); return Tri::Yes;
            case PatKind::Lit: {
                Lit l;
                l.kind = p.litKind;
                l.text = p.litText;
                l.boolValue = p.litBool;
                const auto want = termOfLit(l);
                const auto have = termOf(subject);
                if (!want) {
                    return Tri::Unknown;
                }
                // Numbers match by value (emitCore tests them with `==`).
                return isNumber(want) ? equalAsNumbers(have, want) : exactlyEqual(have, want);
            }
            case PatKind::Construct: {
                const auto have = termOf(subject);
                if (!have) {
                    return Tri::Unknown;
                }
                if (p.args.empty()) {
                    return exactlyEqual(have, atomTerm(p.tag));
                }
                if (have->kind != Term::Kind::Tuple) {
                    return Tri::No;
                }
                if (have->elements.size() != p.args.size() + 1) {
                    return Tri::No;
                }
                const auto tag = exactlyEqual(have->elements[0], atomTerm(p.tag));
                if (tag != Tri::Yes) {
                    return tag;
                }
                const auto* v = std::get_if<Var>(&subject.node);
                const auto* b = v ? current(v->name) : nullptr;
                Tri all = Tri::Yes;
                for (std::size_t i = 0; i < p.args.size(); ++i) {
                    const auto* element = b ? shapeElement(*b, i) : nullptr;
                    if (!element || !*element || !p.args[i]) {
                        all = Tri::Unknown;
                        continue;
                    }
                    const auto each = matches(*p.args[i], **element, out);
                    if (each == Tri::No) {
                        return Tri::No;
                    }
                    if (each == Tri::Unknown) {
                        all = Tri::Unknown;
                    }
                }
                return all;
            }
            default: {
                // A tuple or list pattern: only a value of another kind is
                // known not to match.
                const auto have = termOf(subject);
                if (!have) {
                    return Tri::Unknown;
                }
                if (p.kind == PatKind::List) {
                    // A String taken apart into its characters is a binary.
                    return p.ofString ? Tri::Unknown : Tri::No;
                }
                return have->kind == Term::Kind::Tuple ? Tri::Unknown : Tri::No;
            }
        }
    }

    // Binds each of `bindings` to what it is; returns the names, for
    // unbindAll.
    auto bindAll(Bindings& bindings) -> std::vector<std::string> {
        std::vector<std::string> names;
        for (auto& [name, value] : bindings) {
            const auto* v = std::get_if<Var>(&value->node);
            const int target = v ? idOf(v->name) : 0;
            auto& b = bind(name);
            names.push_back(name);
            if (v && v->name == name) {
                continue; // the same value under the same name
            }
            b.aliasOf = target;
            b.alias = cloneExpr(*value);
        }
        return names;
    }

    auto visit(ExprPtr& e, Match& m) -> void {
        for (auto& s : m.subjects) {
            simplify(s);
        }
        bool atomic = true;
        for (const auto& s : m.subjects) {
            atomic = atomic && s &&
                     (std::holds_alternative<Lit>(s->node) || std::holds_alternative<Var>(s->node));
        }
        if (atomic && m.guards != GuardExpansion::Rescue) {
            std::vector<bool> drop(m.clauses.size(), false);
            for (std::size_t i = 0; i < m.clauses.size(); ++i) {
                auto& clause = m.clauses[i];
                if (clause.patterns.size() != m.subjects.size()) {
                    break;
                }
                Bindings bindings;
                Tri taken = Tri::Yes;
                for (std::size_t k = 0; k < m.subjects.size() && taken != Tri::No; ++k) {
                    if (!clause.patterns[k]) {
                        taken = Tri::Unknown;
                        continue;
                    }
                    const auto each = matches(*clause.patterns[k], *m.subjects[k], bindings);
                    if (each != Tri::Yes) {
                        taken = each == Tri::No ? Tri::No : Tri::Unknown;
                    }
                }
                if (taken == Tri::No) {
                    drop[i] = true;
                    continue;
                }
                if (taken == Tri::Unknown) {
                    break;
                }
                // Taken by its patterns: the guard decides.
                Tri guarded = Tri::Yes;
                if (clause.guard && *clause.guard) {
                    auto names = bindAll(bindings);
                    simplify(*clause.guard);
                    unbindAll(names);
                    const auto* l = std::get_if<Lit>(&(*clause.guard)->node);
                    const auto answer = l ? termOfLit(*l) : nullptr;
                    const auto b = boolOf(answer);
                    // A guard that is not `true` fails a Source match too.
                    guarded = !b ? Tri::Unknown : *b ? Tri::Yes : Tri::No;
                }
                if (guarded == Tri::No) {
                    drop[i] = true;
                    continue;
                }
                if (guarded == Tri::Unknown) {
                    break;
                }
                // This clause is the one: its body, its names bound.
                auto body = std::move(clause.body);
                for (auto it = bindings.rbegin(); it != bindings.rend(); ++it) {
                    body = exprOf(Let{it->first, std::move(it->second), std::move(body)});
                }
                e = std::move(body);
                simplify(e);
                return;
            }
            std::vector<MatchClause> kept;
            for (std::size_t i = 0; i < m.clauses.size(); ++i) {
                if (!drop[i]) {
                    kept.push_back(std::move(m.clauses[i]));
                }
            }
            // When no clause takes the value, it fails at run time as
            // written: every clause stays (none was moved).
            if (!kept.empty()) {
                m.clauses = std::move(kept);
            }
        }
        visitClauses(m.clauses);
        if (m.subjects.size() == 1 && m.guards != GuardExpansion::Rescue) {
            if (caseOfCase(e, m)) {
                simplify(e);
                return;
            }
        }
        sameInEveryArm(e);
        answersItsSubject(e);
        decidedByInnerTest(e);
    }

    // `case A < B of true -> X; false -> case A > B of true -> Y; false -> X
    // end end` (Comparable's `min` on numbers) is the inner match alone:
    // where the outer test holds, the inner one fails and answers X anyway.
    static auto decidedByInnerTest(ExprPtr& e) -> void {
        auto* outer = std::get_if<Match>(&e->node);
        if (!outer || outer->subjects.size() != 1 || outer->guards == GuardExpansion::Rescue) {
            return;
        }
        auto* whenTrue = boolArm(*outer, true);
        auto* whenFalse = boolArm(*outer, false);
        if (!whenTrue || !whenFalse || outer->clauses.size() != 2) {
            return;
        }
        auto* inner = std::get_if<Match>(&(*whenFalse)->node);
        if (!inner || inner->subjects.size() != 1 || inner->clauses.size() != 2 ||
            inner->guards == GuardExpansion::Rescue) {
            return;
        }
        auto* innerFalse = boolArm(*inner, false);
        if (!boolArm(*inner, true) || !innerFalse || !sameAtom(**whenTrue, **innerFalse)) {
            return;
        }
        const auto first = comparedAs(*outer->subjects[0]);
        const auto second = comparedAs(*inner->subjects[0]);
        if (!first || !second || !exclusive(*first, *second)) {
            return;
        }
        auto kept = std::move(*whenFalse);
        e = std::move(kept);
    }

    // The body of the clause of `m` taking `value`, when the clause is the
    // pattern `true` or `false` alone.
    static auto boolArm(Match& m, bool value) -> ExprPtr* {
        for (auto& clause : m.clauses) {
            const auto* p = clause.patterns.size() == 1 ? clause.patterns[0].get() : nullptr;
            if (p && p->kind == PatKind::Lit && p->litKind == LitKind::Bool &&
                p->litBool == value && !(clause.guard && *clause.guard) && clause.body) {
                return &clause.body;
            }
        }
        return nullptr;
    }

    static auto sameAtom(const Expr& a, const Expr& b) -> bool {
        const auto* va = std::get_if<Var>(&a.node);
        const auto* vb = std::get_if<Var>(&b.node);
        if (va || vb) {
            return va && vb && va->name == vb->name;
        }
        const auto* la = std::get_if<Lit>(&a.node);
        const auto* lb = std::get_if<Lit>(&b.node);
        return la && lb && la->kind == lb->kind && la->text == lb->text &&
               la->boolValue == lb->boolValue;
    }

    // A comparison of two names or literals.
    struct Compared {
        Op op;
        const Expr* left;
        const Expr* right;
    };

    static auto comparedAs(const Expr& e) -> std::optional<Compared> {
        const auto op = comparisonOf(e);
        if (!op) {
            return std::nullopt;
        }
        const auto* in = std::get_if<Intrinsic>(&e.node);
        const auto& args = in ? in->args : std::get<Call>(e.node).args;
        for (const auto& arg : args) {
            if (!std::holds_alternative<Var>(arg->node) &&
                !std::holds_alternative<Lit>(arg->node)) {
                return std::nullopt;
            }
        }
        return Compared{*op, args[0].get(), args[1].get()};
    }

    // No two values make both comparisons true.
    static auto exclusive(Compared a, const Compared& b) -> bool {
        if (sameAtom(*a.left, *b.right) && sameAtom(*a.right, *b.left)) {
            a.op = mirrored(a.op);
        } else if (!sameAtom(*a.left, *b.left) || !sameAtom(*a.right, *b.right)) {
            return false;
        }
        static const std::set<std::pair<Op, Op>> disjoint{
            {Op::Lt, Op::Gt},  {Op::Lt, Op::Gte}, {Op::Lt, Op::Eq},  {Op::Gt, Op::Lt},
            {Op::Gt, Op::Lte}, {Op::Gt, Op::Eq},  {Op::Eq, Op::Lt},  {Op::Eq, Op::Gt},
            {Op::Eq, Op::Neq}, {Op::Neq, Op::Eq}, {Op::Lte, Op::Gt}, {Op::Gte, Op::Lt}};
        return disjoint.contains({a.op, b.op});
    }

    // `case A < B of true -> true; false -> false end` is `A < B`; with the
    // answers swapped, `not(A < B)`. Only for a subject that is a Bool.
    static auto answersItsSubject(ExprPtr& e) -> void {
        auto* m = std::get_if<Match>(&e->node);
        if (!m || m->subjects.size() != 1 || m->clauses.size() != 2 ||
            m->guards == GuardExpansion::Rescue || !comparison(*m->subjects[0])) {
            return;
        }
        std::optional<bool> same;
        for (const auto& clause : m->clauses) {
            const auto& p = clause.patterns.empty() ? nullptr : clause.patterns[0].get();
            const auto* body = clause.body ? std::get_if<Lit>(&clause.body->node) : nullptr;
            if (!p || p->kind != PatKind::Lit || p->litKind != LitKind::Bool || !body ||
                body->kind != LitKind::Bool || (clause.guard && *clause.guard)) {
                return;
            }
            const bool each = p->litBool == body->boolValue;
            if (same && *same != each) {
                return;
            }
            same = each;
        }
        if (m->clauses[0].patterns[0]->litBool == m->clauses[1].patterns[0]->litBool) {
            return;
        }
        auto subject = std::move(m->subjects[0]);
        // Erlang orders all terms, so `not (A < B)` is `A >= B`.
        if (!*same) {
            negate(*subject);
        }
        e = std::move(subject);
    }

    static auto negate(Expr& compared) -> void {
        if (auto* in = std::get_if<Intrinsic>(&compared.node)) {
            in->op = negated(in->op);
            return;
        }
        auto& call = std::get<Call>(compared.node);
        call.name = intrinsicCall(negated(*comparisonOp(call.name)));
    }

    // The comparison `e` is, an op or the Erlang operator's call: its
    // answer is always a Bool.
    static auto comparisonOf(const Expr& e) -> std::optional<Op> {
        if (const auto* in = std::get_if<Intrinsic>(&e.node)) {
            return isComparison(in->op) ? std::optional{in->op} : std::nullopt;
        }
        const auto* call = std::get_if<Call>(&e.node);
        if (!call || call->module != names::kErlangBifModule || call->args.size() != 2) {
            return std::nullopt;
        }
        return comparisonOp(call->name);
    }

    static auto comparison(const Expr& e) -> bool {
        return comparisonOf(e).has_value();
    }

    // ---- A match on a match ----
    //
    // Comparable's `max` on numbers, `compare` put in place, is
    //   case (case A < B of true -> 'Less'; false -> case A > B of ... end)
    //        =:= 'Less' of true -> B; false -> A end
    // which these reduce to `case A < B of true -> B; false -> A end`.

    // Each value `e` can answer, if every one is a literal (or, with
    // `comparisons`, a comparison): `e` itself, or the arms of a match whose
    // arms are such (a raising fallback aside).
    static auto literalLeaves(ExprPtr& e, std::vector<ExprPtr*>& leaves, bool comparisons = false)
        -> bool {
        const auto* tag = std::get_if<Construct>(&e->node);
        if (std::holds_alternative<Lit>(e->node) || (tag && tag->args.empty()) ||
            (comparisons && comparison(*e))) {
            leaves.push_back(&e);
            return true;
        }
        auto* m = std::get_if<Match>(&e->node);
        if (!m || m->guards == GuardExpansion::Rescue) {
            return false;
        }
        const auto reachable = reachableClauses(*m);
        if (reachable == 0) {
            return false;
        }
        for (std::size_t i = 0; i < reachable; ++i) {
            auto& clause = m->clauses[i];
            if ((clause.guard && *clause.guard) || !clause.body ||
                !literalLeaves(clause.body, leaves, comparisons)) {
                return false;
            }
        }
        return true;
    }

    // The atom an expression is, if it is one: `'Less'` or `Less`.
    static auto atomOf(const Expr& e) -> std::optional<std::string> {
        if (const auto* l = std::get_if<Lit>(&e.node); l && l->kind == LitKind::Atom) {
            return l->text;
        }
        if (const auto* c = std::get_if<Construct>(&e.node); c && c->args.empty()) {
            return c->tag;
        }
        return std::nullopt;
    }

    // `let x = <atom-armed match> in x == A` (or `!=`): the match, each arm
    // the comparison's answer.
    static auto comparedInArms(ExprPtr& e) -> bool {
        auto* let = std::get_if<Let>(&e->node);
        if (!let || !let->value || !let->body) {
            return false;
        }
        const auto op = comparisonOf(*let->body);
        if (op != Op::Eq && op != Op::Neq) {
            return false;
        }
        const bool equal = op == Op::Eq;
        const auto* in = std::get_if<Intrinsic>(&let->body->node);
        const auto* operands = in ? &in->args : &std::get<Call>(let->body->node).args;
        if (operands->size() != 2) {
            return false;
        }
        const auto* v = std::get_if<Var>(&(*operands)[0]->node);
        const auto wanted = atomOf(*(*operands)[1]);
        if (!v || !wanted || v->name != let->name) {
            return false;
        }
        std::vector<ExprPtr*> leaves;
        if (!std::holds_alternative<Match>(let->value->node) ||
            !literalLeaves(let->value, leaves)) {
            return false;
        }
        std::vector<std::string> atoms;
        for (auto* leaf : leaves) {
            auto atom = atomOf(**leaf);
            if (!atom) {
                return false;
            }
            atoms.push_back(std::move(*atom));
        }
        for (std::size_t i = 0; i < leaves.size(); ++i) {
            *leaves[i] = litBool((atoms[i] == *wanted) == equal);
        }
        e = std::move(let->value);
        return true;
    }

    // `case <literal-armed match> of ... end`: each arm of the inner match
    // answers the outer clause its literal takes, where those are small. A
    // comparison arm takes the whole outer match, when that tells true from
    // false and nothing else.
    auto caseOfCase(ExprPtr& e, Match& outer) -> bool {
        auto& subject = outer.subjects[0];
        bool onBool = reachableClauses(outer) == outer.clauses.size();
        for (const auto& clause : outer.clauses) {
            const auto* p = clause.patterns.empty() ? nullptr : clause.patterns[0].get();
            onBool = onBool && p && p->kind == PatKind::Lit && p->litKind == LitKind::Bool &&
                     !(clause.guard && *clause.guard);
        }
        std::vector<ExprPtr*> leaves;
        if (!std::holds_alternative<Match>(subject->node) ||
            !literalLeaves(subject, leaves, onBool)) {
            return false;
        }
        // Every answer is built before any arm changes: one that does not
        // fit leaves the match as it was.
        std::vector<ExprPtr> answers;
        std::size_t copied = 0;
        for (auto* leaf : leaves) {
            auto answer = comparison(**leaf) ? outerOn(**leaf, outer) : outerAnswer(**leaf, outer);
            if (!answer) {
                return false;
            }
            copied += sizeOf(*answer);
            if (copied > kMaxCopiedArms) {
                return false;
            }
            answers.push_back(std::move(answer));
        }
        for (std::size_t i = 0; i < leaves.size(); ++i) {
            *leaves[i] = std::move(answers[i]);
        }
        e = std::move(subject);
        return true;
    }

    // The outer clause a literal takes, its names bound to it. Null when
    // that is not known.
    auto outerAnswer(const Expr& literal, const Match& outer) -> ExprPtr {
        for (const auto& clause : outer.clauses) {
            if (clause.guard && *clause.guard) {
                return nullptr;
            }
            Bindings bindings;
            const auto taken = matches(*clause.patterns[0], literal, bindings);
            if (taken == Tri::Unknown) {
                return nullptr;
            }
            if (taken == Tri::No) {
                continue;
            }
            auto answer = cloneExpr(*clause.body);
            for (auto it = bindings.rbegin(); it != bindings.rend(); ++it) {
                answer = exprOf(Let{it->first, std::move(it->second), std::move(answer)});
            }
            return answer;
        }
        return nullptr;
    }

    // The outer match, on `subject` instead.
    static auto outerOn(const Expr& subject, const Match& outer) -> ExprPtr {
        Match copy;
        copy.subjects.push_back(cloneExpr(subject));
        for (const auto& clause : outer.clauses) {
            MatchClause each;
            each.patterns.push_back(clonePattern(*clause.patterns[0]));
            each.body = cloneExpr(*clause.body);
            copy.clauses.push_back(std::move(each));
        }
        copy.guards = outer.guards;
        copy.unmatchedAt = outer.unmatchedAt;
        return exprOf(std::move(copy));
    }

    // A match whose arms that can run all answer the same name or literal,
    // bound by none of its patterns, on a subject that cannot fail: that.
    static auto sameInEveryArm(ExprPtr& e) -> void {
        auto* m = std::get_if<Match>(&e->node);
        if (!m || m->guards == GuardExpansion::Rescue) {
            return;
        }
        const auto reachable = reachableClauses(*m);
        if (reachable == 0) {
            return;
        }
        for (const auto& s : m->subjects) {
            if (!s || !pure(*s)) {
                return;
            }
        }
        const Expr* first = nullptr;
        for (std::size_t i = 0; i < reachable; ++i) {
            const auto& clause = m->clauses[i];
            if ((clause.guard && *clause.guard) || !clause.body) {
                return;
            }
            const auto& body = *clause.body;
            const auto* v = std::get_if<Var>(&body.node);
            const auto* l = std::get_if<Lit>(&body.node);
            if (!v && !l) {
                return;
            }
            for (const auto& p : clause.patterns) {
                if (v && p && bindsName(*p, v->name)) {
                    return;
                }
            }
            if (!first) {
                first = &body;
                continue;
            }
            const auto* fv = std::get_if<Var>(&first->node);
            const auto* fl = std::get_if<Lit>(&first->node);
            const bool same = (v && fv && v->name == fv->name) ||
                              (l && fl && l->kind == fl->kind && l->text == fl->text &&
                               l->boolValue == fl->boolValue);
            if (!same) {
                return;
            }
        }
        e = cloneExpr(*first);
    }

    static auto bindsName(const Pattern& p, const std::string& name) -> bool {
        if (p.alias == name || (p.kind == PatKind::Var && p.name == name)) {
            return true;
        }
        for (const auto& a : p.args) {
            if (a && bindsName(*a, name)) {
                return true;
            }
        }
        return p.rest && bindsName(*p.rest, name);
    }

    // ---- Inlining ----

    // Whether `call` goes to this module, by its name or without one: a
    // module reads its own constant as `call 'Kex.Ports':'WIDTH'()`.
    auto toOwnModule(const Call& call) const -> bool {
        return call.module.empty() || call.module == m_mod.name;
    }

    auto calleeOf(const Call& call) -> const FunDef* {
        if (toOwnModule(call)) {
            if (m_loops.contains({call.name, call.arity})) {
                return nullptr;
            }
            const auto found = m_local.find({call.name, call.arity});
            return found == m_local.end() ? nullptr : found->second;
        }
        const auto* fn = foreignFunction(call.module, call.name, call.arity);
        return fn && inlinable(*fn) ? fn : nullptr;
    }

    // The body `callee` runs on `args`: its names made fresh, its parameters
    // bound to the arguments.
    auto instantiate(const FunDef& callee, const Call& call) -> ExprPtr {
        // `@` is in no Kex name, so the copies' names are new.
        const auto suffix = "@i" + std::to_string(++m_copies);
        const Rename rename = [&](const std::string& n) { return n + suffix; };
        ExprPtr out;
        const auto& first = callee.clauses.front();
        bool plain = callee.clauses.size() == 1 && !(first.guard && *first.guard);
        for (const auto& p : first.params) {
            plain = plain && p && (p->kind == PatKind::Var || p->kind == PatKind::Wild) &&
                    p->alias.empty();
        }
        if (plain) {
            out = cloneExpr(*first.body, rename);
            stripTailReturns(out);
            for (std::size_t i = first.params.size(); i-- > 0;) {
                if (first.params[i]->kind == PatKind::Var) {
                    out = exprOf(
                        Let{rename(first.params[i]->name), cloneExpr(*call.args[i]), std::move(out),
                            first.params[i]->proven});
                }
            }
        } else {
            Match m;
            for (const auto& a : call.args) {
                m.subjects.push_back(cloneExpr(*a));
            }
            for (const auto& clause : callee.clauses) {
                MatchClause c;
                for (const auto& p : clause.params) {
                    c.patterns.push_back(clonePattern(*p, rename));
                }
                if (clause.guard && *clause.guard) {
                    c.guard = cloneExpr(**clause.guard, rename);
                }
                c.body = cloneExpr(*clause.body, rename);
                stripTailReturns(c.body);
                m.clauses.push_back(std::move(c));
            }
            // What the callee's own head raised for arguments no clause
            // takes: a Core `case` must take every value.
            if (!irrefutable(m.clauses.back())) {
                MatchClause fallback;
                for (std::size_t i = 0; i < call.args.size(); ++i) {
                    auto any = std::make_unique<Pattern>();
                    any->kind = PatKind::Wild;
                    fallback.patterns.push_back(std::move(any));
                }
                Call raise{names::kErlangBifModule, names::kErlangError, 1, {}};
                raise.args.push_back(lit(LitKind::Atom, names::kFunctionClause));
                fallback.body = exprOf(std::move(raise));
                m.clauses.push_back(std::move(fallback));
            }
            out = exprOf(std::move(m));
        }
        if (!toOwnModule(call)) {
            redirectLocalCalls(*out, call.module);
        }
        return out;
    }

    // The remote call `e` ends in when everything before it, a chain of
    // lets, cannot fail and the call's arguments are names and literals: a
    // function that only forwards its call. Null for any other, and for one
    // that raises: a copy without its fallback clause (dropRaisingFallback)
    // would raise a reason of its own.
    static auto forwardedCall(ExprPtr& e) -> Call* {
        if (auto* let = std::get_if<Let>(&e->node)) {
            return let->value && pure(*let->value) ? forwardedCall(let->body) : nullptr;
        }
        auto* call = std::get_if<Call>(&e->node);
        if (!call || call->module.empty() || raisesOnly(*e)) {
            return nullptr;
        }
        for (const auto& a : call->args) {
            if (!a ||
                !(std::holds_alternative<Var>(a->node) || std::holds_alternative<Lit>(a->node))) {
                return nullptr;
            }
        }
        return call;
    }

    static auto placeStateCalls(Expr& e, const std::string& site) -> void {
        if (auto* c = std::get_if<Call>(&e.node);
            c && names::isErlangStateModule(c->module) && c->faultSite.empty()) {
            c->faultSite = site;
        }
        forEachChild(e, [&](ExprPtr& c) {
            if (c) {
                placeStateCalls(*c, site);
            }
        });
    }

    auto tryInline(ExprPtr& e) -> void {
        const auto& call = std::get<Call>(e->node);
        if (m_depth >= kMaxDepth) {
            return;
        }
        const auto* callee = calleeOf(call);
        if (!callee) {
            return;
        }
        const std::tuple<std::string, std::string, int> key{
            toOwnModule(call) ? "" : call.module, call.name, call.arity};
        if (m_inProgress.contains(key)) {
            return;
        }
        std::size_t size = 0;
        for (const auto& clause : callee->clauses) {
            size += sizeOf(*clause.body);
        }
        if (size > m_budget) {
            return;
        }
        m_budget -= size;
        // What the checker proved of the receiver holds in the copy made for
        // this call, and no further: a dispatcher's arms test one variable
        // for a type each, and what one arm's call proved is not so in the
        // next.
        struct Restore {
            Simplifier& simplifier;
            std::string name;
            int id = 0;
            Proven before;
            ~Restore() {
                if (auto* b = simplifier.current(name); b && b->id == id) {
                    b->proven = before;
                }
            }
        } restore{*this, {}, 0, {}};
        if (const auto* v = call.args.empty() ? nullptr : std::get_if<Var>(&call.args[0]->node)) {
            if (auto* b = current(v->name)) {
                restore.name = v->name;
                restore.id = b->id;
                restore.before = b->proven;
                prove(*b, call.receiver);
            }
        }
        // The callee simplified, with what it calls inlined in turn when
        // `nested`; else the deepest level is set, which inlines nothing more.
        const auto simplified = [&](bool nested) {
            auto copy = instantiate(*callee, call);
            m_inProgress.insert(key);
            const auto depth = m_depth;
            m_depth = nested ? m_depth + 1 : kMaxDepth;
            simplify(copy);
            m_depth = depth;
            m_inProgress.erase(key);
            return copy;
        };
        const auto fits = [&](ExprPtr& copy) {
            return (pure(*copy, Effects::State) && sizeOf(*copy) <= kMaxInlinedSize) ||
                   forwardedCall(copy);
        };
        // First with what it calls left as calls: one too big even so is
        // left, before anything it calls is tried (a dispatcher such as
        // `into/2` has an arm per collection, each inlining its own). Only
        // its size counts here: what it calls, inlined, may be what makes it
        // pure (`max/Number`'s comparison). Then with them inlined, taken if
        // that fits; else as it was, if that does: what they add can make it
        // too big where its own body is a call on (`showValue/Showable` is
        // `kex_intrinsic_kex:show(this)`, whose clauses are more than the
        // call they replace).
        auto candidate = simplified(false);
        if (sizeOf(*candidate) > kMaxInlinedSize && !forwardedCall(candidate)) {
            return;
        }
        if (m_depth + 1 < kMaxDepth) {
            if (auto nested = simplified(true); fits(nested) || !fits(candidate)) {
                candidate = std::move(nested);
            }
        }
        // A constant that works its value out does it once, where it is
        // defined (FunDef::isFreeFunction, emit_core's cachesValue).
        if (callee->arity == 0 && callee->isFreeFunction && worksOut(*candidate)) {
            return;
        }
        if (!toOwnModule(call) && holdsLongString(*candidate)) {
            return;
        }
        if (pure(*candidate, Effects::State) && sizeOf(*candidate) <= kMaxInlinedSize) {
            // What touches Erlang's state came without a place out of another
            // module (copyableFunctions): it names the call it is written in
            // place of.
            placeStateCalls(*candidate, call.faultSite);
            e = std::move(candidate);
        } else if (auto* forwarded = forwardedCall(candidate)) {
            // The prelude's `take/List` is `kex_intrinsic_list:take(this, n)`:
            // calling that directly saves a call. A fault from library code
            // names the call the program wrote, so the forwarded call takes
            // that one's place; a function of the program's own keeps the
            // place its call already names.
            if (!toOwnModule(call)) {
                forwarded->faultSite = call.faultSite;
            }
            forwarded->tail = call.tail;
            e = std::move(candidate);
        }
    }
};

} // namespace

auto simplifyModule(Module& mod) -> void {
    Simplifier(mod).run();
}

namespace {

// Whether `e` builds a record or a variant. How one is shown is asked of the
// module that declares it, which is only loaded by a call into it: a caller
// holding a copy of the body would show a bare tuple.
auto buildsTagged(const Expr& e) -> bool {
    return std::holds_alternative<Construct>(e.node) ||
           anyChild(e, [](const ExprPtr& c) { return buildsTagged(*c); });
}

// What a table of functions keeps of `fn`: its clauses.
auto tableCopy(const FunDef& fn) -> FunDef {
    FunDef copy;
    copy.name = fn.name;
    copy.arity = fn.arity;
    for (const auto& clause : fn.clauses) {
        FunClause c;
        for (const auto& p : clause.params) {
            c.params.push_back(clonePattern(*p));
        }
        if (clause.guard && *clause.guard) {
            c.guard = cloneExpr(**clause.guard);
        }
        c.body = cloneExpr(*clause.body);
        copy.clauses.push_back(std::move(c));
    }
    return copy;
}

// Takes the places off the calls in `e` that touch Erlang's state: a table
// holds none, and the caller that copies `e` gives them its own.
auto unplaceStateCalls(Expr& e) -> void {
    if (auto* c = std::get_if<Call>(&e.node); c && names::isErlangStateModule(c->module)) {
        c->faultSite.clear();
    }
    forEachChild(e, [](ExprPtr& c) {
        if (c) {
            unplaceStateCalls(*c);
        }
    });
}

// Whether `e` is only a call into the runtime, on names and literals: what a
// standard library function that forwards (`Bits.shiftRight`) is. A call
// written in a program has its place (Call::faultSite), and stays in the
// function it is written in.
auto forwardsToRuntime(const Expr& e) -> bool {
    const auto* call = std::get_if<Call>(&e.node);
    return call && !call->module.empty() && call->faultSite.empty() &&
           call->module.starts_with(kIntrinsicModulePrefix) &&
           std::ranges::all_of(call->args, [](const ExprPtr& a) {
               return a && (std::holds_alternative<Var>(a->node) ||
                            std::holds_alternative<Lit>(a->node));
           });
}

// Takes off the clause that only raises, for a receiver of another type
// (a `make` function's last). A caller copies `fn` only where the clauses left
// take what it passes: where the receiver's type is proven.
auto dropRaisingFallback(FunDef& fn) -> void {
    if (fn.clauses.size() > 1 && raisesOnly(*fn.clauses.back().body)) {
        fn.clauses.pop_back();
    }
}

} // namespace

auto inlinableFunctions(const Module& mod) -> std::vector<FunDef> {
    std::vector<FunDef> out;
    for (const auto& [_, fn] : inlinableIndex(mod)) {
        out.push_back(tableCopy(*fn));
    }
    return out;
}

auto copyableFunctions(const Module& mod) -> std::vector<FunDef> {
    std::vector<FunDef> out;
    for (const auto& [_, fn] : inlinableIndex(mod)) {
        if (!fn->exported) {
            continue;
        }
        auto copy = tableCopy(*fn);
        dropRaisingFallback(copy);
        std::size_t size = 0;
        const auto travels = std::ranges::all_of(copy.clauses, [&](FunClause& clause) {
            stripTailReturns(clause.body);
            unplaceStateCalls(*clause.body);
            size += sizeOf(*clause.body);
            const bool guarded = clause.guard && *clause.guard;
            if (guarded) {
                size += sizeOf(**clause.guard);
            }
            return (pure(*clause.body, Effects::State) || forwardsToRuntime(*clause.body)) &&
                   (!guarded || pure(**clause.guard)) && !holdsLongString(*clause.body) &&
                   !buildsTagged(*clause.body);
        });
        const auto constantAtWork =
            fn->arity == 0 && fn->isFreeFunction && worksOut(*copy.clauses.front().body);
        if (travels && size <= kMaxInlinedSize && !constantAtWork) {
            out.push_back(std::move(copy));
        }
    }
    return out;
}

auto setUnitModules(const std::vector<Module>& modules) -> void {
    unitModules().clear();
    for (const auto& module : modules) {
        unitModules().emplace(module.name, inlinableIndex(module));
    }
}

auto clearUnitModules() -> void {
    unitModules().clear();
}

auto setProgramFunctions(ForeignFunctions load) -> void {
    programRegistry().set(std::move(load));
}

auto setInlinableFunctions(ForeignFunctions load) -> void {
    inlineRegistry().set(std::move(load));
}

auto setProgramModules(std::set<std::string> roots) -> void {
    programModules() = std::move(roots);
}

} // namespace kex::ir
