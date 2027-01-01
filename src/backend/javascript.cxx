// The JavaScript backend: a whole program as one ES module, beside the runtime
// it imports (runtime/js/kex_runtime.mjs, which says how each value is kept).
#include "emitting.hxx"

#include "../common/utf8.hxx"
#include "../ir/walk.hxx"
#include "generated_runtimes.hxx"

#include <cstdio>
#include <functional>
#include <set>

namespace kex::backend {

namespace {

using ir::Expr;
using ir::ExprPtr;
using ir::LitKind;
using ir::Op;
using ir::PatKind;
using ir::Pattern;

constexpr const char* kFile = "kex_runtime.mjs";
constexpr const char* kTarget = "JavaScript";

auto quoted(const std::string& text) -> std::string {
    std::string out = "\"";
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (byte < 0x20 || byte == 0x7f) {
            char escaped[8];
            std::snprintf(escaped, sizeof escaped, "\\u%04x", byte);
            out += escaped;
        } else {
            out += c;
        }
    }
    return out + "\"";
}

// Past 2^53 an Integer is a BigInt.
auto integer(const std::string& text) -> std::string {
    const auto digits = text.size() - (text.starts_with('-') ? 1 : 0);
    if (digits <= 15) {
        return text;
    }
    return "kex.normal(" + text + "n)";
}

// With the digits that give the same number back.
auto bareFloat(const std::string& text) -> std::string {
    char written[32];
    std::snprintf(written, sizeof written, "%.17g", floatOf(text));
    return written;
}

class Emitter {
public:
    explicit Emitter(const WholeProgram& program) {
        for (const auto& function : program.functions) {
            m_functions.emplace(key(function.name, function.arity), fresh(function.name));
        }
        for (const auto& function : program.functions) {
            emitFunction(function);
        }
        m_out += "\n" + shapes(program);
        if (program.allowsMocks) {
            m_out += "kex.allowMocks();\n";
        }
        m_out += "kex.start(" + m_functions.at(key(program.main, program.mainArity)) + ");\n";
    }

    auto text() const -> std::string {
        return "import * as kex from \"./" + std::string(kFile) + "\";\n" + m_out;
    }

private:
    // Where an expression's value goes.
    struct Into {
        enum Kind { Return, Assign, Nowhere } kind;
        // The variable, or for a value that goes nowhere the place that drops it.
        std::string name;

        auto operator==(const Into&) const -> bool = default;
    };

    // A local function in scope (`calls` in emitting.hxx).
    struct Local {
        const ir::LetRec* node;
        // The names bound around it.
        Names<std::string> names;
        std::vector<std::string> params;
        // Where its value goes, and the labels that enter it and repeat it, once
        // those are written.
        Into into;
        std::string enter;
        std::string loop;
    };

    // What the runtime is told of the program's values, to write them out.
    auto shapes(const WholeProgram& program) const -> std::string {
        if (program.shapes.empty()) {
            return {};
        }
        std::string out = "kex.setShapes([\n";
        for (const auto& [key, made] : program.shapes) {
            std::string fields = "null";
            if (made.shape->fields) {
                std::vector<std::string> names;
                for (const auto& field : *made.shape->fields) {
                    names.push_back(quoted(field));
                }
                fields = "[" + joined(names) + "]";
            }
            const auto own = [&](const std::string& name, int arity) {
                return name.empty() ? "null" : m_functions.at(this->key(name, arity));
            };
            out += "  [" +
                   joined(
                       {quoted(key.first), std::to_string(key.second), quoted(made.shape->type),
                        quoted(made.shape->owner), quoted(made.shape->shown), fields,
                        own(made.show, 1), own(made.compare, 2), own(made.fromNumber, 2)}) +
                   "],\n";
        }
        return out + "]);\n";
    }

    static auto key(const std::string& name, int arity) -> std::string {
        return name + "/" + std::to_string(arity);
    }

    // A name no other has, that says which IR name it is for.
    auto fresh(const std::string& name) -> std::string {
        std::string out = intrinsicIdentifier(name);
        return out + "$" + std::to_string(m_count++);
    }

    auto line(const std::string& text) -> void {
        m_out += std::string(m_depth * 2, ' ') + text + "\n";
    }

    // Everything `emit` writes, in braces after `head`.
    auto block(const std::string& head, const std::function<void()>& emit) -> void {
        line(head + (head.empty() ? "{" : " {"));
        m_depth++;
        emit();
        m_depth--;
        line("}");
    }

    auto emitFunction(const ir::FunDef& function) -> void {
        const Names<std::string>::Scope scope(m_names);
        std::vector<std::string> params;
        std::vector<std::string> subjects;
        for (int i = 0; i < function.arity; i++) {
            params.push_back("p" + std::to_string(i));
            subjects.push_back("a" + std::to_string(i));
        }
        m_self = key(function.name, function.arity);
        m_loops = false;
        // The body comes first: it says whether the function calls itself last.
        std::string before;
        std::swap(before, m_out);
        m_depth = 2;
        // Constants of one round, so that a block keeps the values of its own.
        for (int i = 0; i < function.arity; i++) {
            line("const " + subjects[i] + " = " + params[i] + ";");
        }
        choose(subjects, clausesOf(function), {Into::Return, {}});
        std::string body;
        std::swap(body, m_out);
        std::swap(before, m_out);
        m_depth = 0;
        m_out += "\n// " + m_self + "\n";
        m_out += "function " + m_functions.at(m_self) + "(" + joined(params) + ") {\n";
        m_out += m_loops ? "  self: for (;;) {\n" : "  {\n";
        m_out += body + "  }\n}\n";
        m_self.clear();
    }

    static auto joined(const std::vector<std::string>& parts) -> std::string {
        std::string out;
        for (const auto& part : parts) {
            out += (out.empty() ? "" : ", ") + part;
        }
        return out;
    }

    // The first clause that takes `subjects`, constants all of them.
    auto choose(
        const std::vector<std::string>& subjects,
        const std::vector<Clause>& clauses,
        const Into& into,
        const std::string& otherwise = "kex.noClause();") -> void {
        const auto done = "chosen$" + std::to_string(m_count++);
        block(into.kind == Into::Return ? "" : done + ":", [&] {
            for (const auto& clause : clauses) {
                const Names<std::string>::Scope scope(m_names);
                std::vector<std::string> tests;
                for (std::size_t i = 0; i < subjects.size(); i++) {
                    take(*(*clause.patterns)[i], subjects[i], tests);
                }
                std::string condition;
                for (const auto& test : tests) {
                    condition += (condition.empty() ? "" : " && ") + test;
                }
                const bool guarded = *clause.guard && **clause.guard;
                const auto body = [&] {
                    emit(*clause.body, into);
                    if (into.kind != Into::Return) {
                        line("break " + done + ";");
                    }
                };
                const auto taken = [&] {
                    if (guarded) {
                        block("if (" + value(**clause.guard) + " === true)", body);
                    } else {
                        body();
                    }
                };
                if (tests.empty() && !guarded) {
                    body();
                    return;
                }
                block(tests.empty() ? "" : "if (" + condition + ")", taken);
            }
            line(otherwise);
        });
    }

    // What `pattern` asks of the value `path` reads, and the names it binds.
    auto take(const Pattern& pattern, const std::string& path, std::vector<std::string>& tests)
        -> void {
        if (!pattern.alias.empty()) {
            m_names.bind(pattern.alias, path);
        }
        switch (pattern.kind) {
            case PatKind::Wild: return;
            case PatKind::Var: m_names.bind(pattern.name, path); return;
            case PatKind::Lit: {
                const ir::Lit lit{pattern.litKind, pattern.litText, pattern.litBool};
                const bool number = lit.kind == LitKind::Int || lit.kind == LitKind::Float;
                if (isBare(pattern.proven.type)) {
                    // `==`: a large Integer is a BigInt.
                    tests.push_back(path + " == " + literal(lit));
                } else if (number && pattern.proven.type.kind != ir::Type::Kind::Integer) {
                    tests.push_back("kex.sameNumber(" + path + ", " + boxed(lit) + ")");
                } else {
                    tests.push_back(path + " === " + boxed(lit));
                }
                return;
            }
            case PatKind::Construct:
                if (pattern.args.empty()) {
                    tests.push_back(path + " === " + atom(pattern.tag));
                    return;
                }
                tests.push_back(
                    "kex.isTagged(" + path + ", " + quoted(pattern.tag) + ", " +
                    std::to_string(pattern.args.size()) + ")");
                for (std::size_t i = 0; i < pattern.args.size(); i++) {
                    take(*pattern.args[i], path + ".fields[" + std::to_string(i) + "]", tests);
                }
                return;
            case PatKind::Tuple:
                tests.push_back(
                    "kex.isTuple(" + path + ", " + std::to_string(pattern.args.size()) + ")");
                for (std::size_t i = 0; i < pattern.args.size(); i++) {
                    take(*pattern.args[i], path + "[" + std::to_string(i) + "]", tests);
                }
                return;
            case PatKind::List: {
                if (pattern.ofString) {
                    takeString(pattern, path, tests);
                    return;
                }
                auto rest = path;
                for (const auto& element : pattern.args) {
                    tests.push_back("kex.isCons(" + rest + ")");
                    take(*element, rest + ".head", tests);
                    rest += ".tail";
                }
                if (pattern.rest) {
                    take(*pattern.rest, rest, tests);
                } else {
                    tests.push_back(rest + " === kex.nil");
                }
                return;
            }
        }
    }

    // The first characters of a String, and what follows them.
    auto
    takeString(const Pattern& pattern, const std::string& path, std::vector<std::string>& tests)
        -> void {
        const auto count = std::to_string(pattern.args.size());
        tests.push_back(
            (pattern.rest ? "kex.hasCharacters(" : "kex.isCharacters(") + path + ", " + count +
            ")");
        for (std::size_t i = 0; i < pattern.args.size(); i++) {
            take(*pattern.args[i], "kex.charAt(" + path + ", " + std::to_string(i) + ")", tests);
        }
        if (pattern.rest) {
            take(*pattern.rest, "kex.string_drop(" + path + ", " + count + ")", tests);
        }
    }

    static auto atom(const std::string& name) -> std::string {
        if (name == "true" || name == "false") {
            return name;
        }
        return "kex.atom(" + quoted(name) + ")";
    }

    static auto literal(const ir::Lit& l) -> std::string {
        switch (l.kind) {
            case LitKind::Int: return integer(l.text);
            case LitKind::String: return quoted(l.text);
            case LitKind::Bool: return l.boolValue ? "true" : "false";
            case LitKind::None: return atom("None");
            case LitKind::Atom: return atom(l.text);
            case LitKind::Float: return bareFloat(l.text);
            case LitKind::Char:
                return "kex.char(" + std::to_string(utf8::codepointOf(l.text)) + ")";
            case LitKind::EmptyMap: return "kex.emptyMap";
        }
        return "undefined";
    }

    // A literal as a value that says what it is.
    static auto boxed(const ir::Lit& l) -> std::string {
        return l.kind == LitKind::Float ? "new kex.Float(" + literal(l) + ")" : literal(l);
    }

    auto values(const std::vector<ExprPtr>& args) -> std::vector<std::string> {
        std::vector<std::string> out;
        for (const auto& arg : args) {
            out.push_back(value(arg));
        }
        return out;
    }

    // `e` as an expression that is only read: a literal, or a constant that
    // the lines written here have set.
    auto value(const ExprPtr& e) -> std::string {
        if (const auto* l = std::get_if<ir::Lit>(&e->node)) {
            return literal(*l);
        }
        if (const auto* variable = std::get_if<ir::Var>(&e->node)) {
            return nameOf(*variable, m_names, kTarget);
        }
        if (const auto* converted = std::get_if<ir::Convert>(&e->node);
            converted && !conversion(*converted)) {
            return value(converted->value);
        }
        const auto name = fresh("t");
        set(name, e);
        return name;
    }

    // Declares `name` with the value of `e`.
    auto set(const std::string& name, const ExprPtr& e) -> void {
        if (auto simple = simpleValue(*e)) {
            line("const " + name + " = " + *simple + ";");
            return;
        }
        line("let " + name + ";");
        emit(e, {Into::Assign, name});
    }

    // An expression without statements of its own; nothing for one with.
    auto simpleValue(const Expr& e) -> std::optional<std::string> {
        return std::visit(
            [&](const auto& n) -> std::optional<std::string> { return simple(n); }, e.node);
    }

    auto simple(const ir::Lit& n) -> std::string {
        return literal(n);
    }
    auto simple(const ir::Var& n) -> std::string {
        return nameOf(n, m_names, kTarget);
    }
    auto simple(const ir::Call& n) -> std::optional<std::string> {
        if (localOf(n)) {
            return std::nullopt;
        }
        if (n.module.empty() && !m_functions.contains(key(n.name, n.arity))) {
            unsupportedCall(kTarget);
        }
        const auto name = n.module == kIntrinsic ? "kex." + intrinsicIdentifier(n.name)
                                                 : m_functions.at(key(n.name, n.arity));
        return name + "(" + joined(values(n.args)) + ")";
    }
    auto simple(const ir::CallIndirect& n) -> std::string {
        auto args = values(n.args);
        args.insert(args.begin(), value(n.callee));
        return "kex.apply(" + joined(args) + ")";
    }
    auto simple(const ir::Construct& n) -> std::string {
        return n.args.empty()
                   ? atom(n.tag)
                   : "new kex.Tagged(" + quoted(n.tag) + ", [" + joined(values(n.args)) + "])";
    }
    auto simple(const ir::MakeTuple& n) -> std::string {
        return "[" + joined(values(n.elements)) + "]";
    }
    auto simple(const ir::MakeList& n) -> std::string {
        const auto elements = values(n.elements);
        std::string list = n.rest ? value(*n.rest) : "kex.nil";
        for (auto at = elements.rbegin(); at != elements.rend(); ++at) {
            list = "new kex.Cons(" + *at + ", " + list + ")";
        }
        return list;
    }
    auto simple(const ir::FieldGet& n) -> std::string {
        return "kex.field(" + value(n.record) + ", " + std::to_string(n.position) + ")";
    }
    auto simple(const ir::Convert& n) -> std::optional<std::string> {
        const auto* convert = conversion(n);
        return convert ? convert + ("(" + value(n.value) + ")") : simpleValue(*n.value);
    }
    // What makes a Float bare, or a value that says what it is; null for the
    // conversions that change nothing.
    static auto conversion(const ir::Convert& n) -> const char* {
        if (isBare(n.from) == isBare(n.to)) {
            return nullptr;
        }
        return isBare(n.to) ? "kex.floatValue" : "new kex.Float";
    }
    template <OneOf<
        ir::Let,
        ir::Seq,
        ir::Match,
        ir::Lambda,
        ir::Return,
        ir::LetRec,
        ir::TryThrow,
        ir::TryCatch> Node>
    auto simple(const Node&) -> std::nullopt_t {
        return std::nullopt;
    }
    template <Unsupported Node>
    auto simple(const Node& n) -> std::nullopt_t {
        unsupported(described(n), kTarget);
    }

    auto simple(const ir::Intrinsic& n) -> std::optional<std::string> {
        const auto call = [&](const std::string& name) {
            return "kex." + name + "(" + joined(values(n.args)) + ")";
        };
        const auto isA = [&](const std::string& type) {
            return "typeof " + value(n.args[0]) + " === \"" + type + "\"";
        };
        // With the place it is written at, which a failure names.
        const auto arithmetic = [&](const std::string& name) {
            auto args = values(n.args);
            if (n.operands != ir::Operands::Integer || n.op == Op::Quot) {
                args.push_back(quoted(n.overflowSite));
            }
            return "kex." + name + "(" + joined(args) + ")";
        };
        if (n.operands == ir::Operands::Float && !n.raw) {
            if (const auto* name = bareArithmetic(n.op)) {
                return arithmetic(name);
            }
            const auto args = values(n.args);
            if (n.op == Op::Neg) {
                return "(-(" + args[0] + "))";
            }
            // The same value too: `0.0` is not `-0.0`.
            if (n.op == Op::Eq || n.op == Op::Neq) {
                return (n.op == Op::Eq ? "Object.is(" : "!Object.is(") + joined(args) + ")";
            }
            if (const auto* compared = bareComparison(n.op)) {
                return "(" + args[0] + compared + args[1] + ")";
            }
        }
        switch (n.op) {
            case Op::And:
            case Op::Or:
            case Op::Both:
            case Op::Either: return std::nullopt;
            case Op::Add: return arithmetic("add");
            case Op::Sub: return arithmetic("sub");
            case Op::Mul: return arithmetic("mul");
            case Op::Neg: return call("neg");
            case Op::Quot: return arithmetic("div");
            case Op::Mod: return call("rem");
            case Op::SameNumber: return call("sameNumber");
            case Op::Eq: return call("equal");
            case Op::OtherNumber: return call("otherNumber");
            case Op::Neq: return call("unequal");
            case Op::Lt: return call("less");
            case Op::Gt: return call("greater");
            case Op::Lte: return call("atMost");
            case Op::Gte: return call("atLeast");
            case Op::Not: return call("not");
            case Op::Join: return call("join");
            case Op::TupleSize: return call("tupleSize");
            case Op::Div: return arithmetic("div");
            case Op::Pow: return arithmetic("number_pow");
            case Op::IsInteger: return call("isInteger");
            case Op::IsFloat: return call("isFloat");
            case Op::IsNumber: return call("isNumber");
            case Op::IsString: return isA("string");
            case Op::IsBool: return isA("boolean");
            case Op::IsFunction: return isA("function");
            case Op::IsAtom: return call("isAtom");
            case Op::IsList: return call("isList");
            case Op::IsMap: return call("isMap");
            case Op::IsTuple: return call("isAnyTuple");
            case Op::TakesArguments: return call("takesArguments");
            case Op::IsTagged: {
                const auto tested = value(n.args[0]);
                const auto shape = shapeOf(n, kTarget);
                return "kex.isTagged(" + tested + ", " + quoted(shape.tag) + ", " +
                       std::to_string(shape.fields) + ")";
            }
            // No program has such a value yet.
            case Op::IsProcess:
            case Op::IsReference: (void)value(n.args[0]); return "false";
        }
        return std::nullopt;
    }

    static auto bareArithmetic(Op op) -> const char* {
        switch (op) {
            case Op::Add: return "floatAdd";
            case Op::Sub: return "floatSubtract";
            case Op::Mul: return "floatMultiply";
            case Op::Div: return "floatDivide";
            default: return nullptr;
        }
    }
    static auto bareComparison(Op op) -> const char* {
        switch (op) {
            case Op::SameNumber: return " === ";
            case Op::OtherNumber: return " !== ";
            case Op::Lt: return " < ";
            case Op::Gt: return " > ";
            case Op::Lte: return " <= ";
            case Op::Gte: return " >= ";
            default: return nullptr;
        }
    }

    auto emit(const ExprPtr& e, const Into& into) -> void {
        std::visit([&](const auto& n) { write(n, into); }, e->node);
    }

    auto write(const ir::Let& n, const Into& into) -> void {
        const Names<std::string>::Scope scope(m_names);
        std::string name;
        if (const auto* same = convertedName(*n.value)) {
            name = nameOf(*same, m_names, kTarget);
        } else {
            name = fresh(n.name);
            const Names<std::string>::Scope inner(m_names);
            set(name, n.value);
        }
        m_names.bind(n.name, name);
        emit(n.body, into);
    }
    auto write(const ir::Convert& n, const Into& into) -> void {
        if (conversion(n)) {
            deliver(*simple(n), into);
        } else {
            emit(n.value, into);
        }
    }
    auto write(const ir::Seq& n, const Into& into) -> void {
        for (const auto& part : n.exprs) {
            emit(part, &part == &n.exprs.back() ? into : Into{Into::Nowhere, fresh("dropped")});
        }
    }
    auto write(const ir::Match& n, const Into& into) -> void {
        choose(values(n.subjects), clausesOf(n), into);
    }
    auto write(const ir::Return& n, const Into&) -> void {
        if (m_inLambda) {
            unsupported("a `return` in a block", kTarget);
        }
        emit(n.value, {Into::Return, {}});
    }
    auto write(const ir::TryThrow& n, const Into&) -> void {
        line("throw new kex.TryFailure(" + value(n.error) + ");");
    }
    auto write(const ir::TryCatch& n, const Into& into) -> void {
        const auto site = fresh("site");
        line("const " + site + " = kex.placeNow();");
        block("try", [&] {
            const Names<std::string>::Scope scope(m_names);
            const bool outer = std::exchange(m_inTry, true);
            emit(n.body, into);
            m_inTry = outer;
        });
        const auto caught = fresh("caught");
        block("catch (" + caught + ")", [&] {
            const auto error = fresh("error");
            line(
                "const " + error + " = kex.rescued(" + caught + ", " +
                (n.tryOnly ? "true" : "false") + ", " + site + ");");
            choose({error}, clausesOf(n), into, "throw new kex.TryFailure(" + error + ");");
        });
    }
    auto write(const ir::Intrinsic& n, const Into& into) -> void {
        const auto both = connective(n.op);
        if (!both) {
            deliver(*simple(n), into);
            return;
        }
        const auto left = value(n.args[0]);
        block("if (" + left + " === " + (*both ? "true" : "false") + ")", [&] {
            emit(n.args[1], into);
        });
        block("else", [&] { deliver(*both ? "false" : "true", into); });
    }
    auto write(const ir::Call& n, const Into& into) -> void {
        if (auto* local = localOf(n)) {
            write(n, *local, into);
            return;
        }
        // A call in a `trying` is over before that is.
        if (into.kind != Into::Return || m_inLambda || m_inTry || !n.module.empty() ||
            key(n.name, n.arity) != m_self) {
            deliver(*simple(n), into);
            return;
        }
        // The arguments are this round's constants: none reads a parameter.
        const auto args = values(n.args);
        for (std::size_t i = 0; i < args.size(); i++) {
            line("p" + std::to_string(i) + " = " + args[i] + ";");
        }
        m_loops = true;
        line("continue self;");
    }

    // ── Local functions ─────────────────────────────────────────────────────

    auto localOf(const ir::Call& call) -> Local* {
        for (auto at = m_locals.rbegin(); at != m_locals.rend(); ++at) {
            if (calls(call, *(*at)->node)) {
                return *at;
            }
        }
        return nullptr;
    }

    auto write(const ir::LetRec& n, const Into& into) -> void {
        Local local{&n, m_names, {}, into, {}, {}};
        for (const auto& param : n.params) {
            local.params.push_back(fresh(param));
        }
        m_locals.push_back(&local);
        if (entriesOf(n) <= 1) {
            emit(n.contBody, into);
            m_locals.pop_back();
            return;
        }
        for (const auto& param : local.params) {
            line("let " + param + ";");
        }
        const auto done = fresh("done");
        block(into.kind == Into::Return ? "" : done + ":", [&] {
            local.enter = fresh("enter");
            block(local.enter + ":", [&] {
                emit(n.contBody, into);
                if (into.kind != Into::Return) {
                    line("break " + done + ";");
                }
            });
            repeat(local);
        });
        m_locals.pop_back();
    }

    auto write(const ir::Call& n, Local& local, const Into& into) -> void {
        const bool entered = !local.enter.empty() || !local.loop.empty();
        if (entered && into != local.into) {
            unsupportedCall(kTarget);
        }
        const auto args = values(n.args);
        for (std::size_t i = 0; i < args.size(); i++) {
            line((entered ? "" : "let ") + local.params[i] + " = " + args[i] + ";");
        }
        if (!local.loop.empty()) {
            line("continue " + local.loop + ";");
        } else if (!local.enter.empty()) {
            line("break " + local.enter + ";");
        } else {
            local.into = into;
            repeat(local);
            local.loop.clear();
        }
    }

    // The body of `local`, until a round of it does not call it again.
    auto repeat(Local& local) -> void {
        local.loop = fresh(local.node->name);
        const auto outer = std::exchange(m_names, local.names);
        block(local.loop + ": for (;;)", [&] {
            // Constants of one round, as a function's are.
            for (std::size_t i = 0; i < local.params.size(); i++) {
                const auto name = fresh(local.node->params[i]);
                line("const " + name + " = " + local.params[i] + ";");
                m_names.bind(local.node->params[i], name);
            }
            emit(local.node->funBody, local.into);
            if (local.into.kind != Into::Return) {
                line("break " + local.loop + ";");
            }
        });
        m_names = outer;
    }

    auto write(const ir::Lambda& n, const Into& into) -> void {
        // None outside is entered from a block.
        const auto outerLocals = std::exchange(m_locals, {});
        const Names<std::string>::Scope scope(m_names);
        std::vector<std::string> params;
        for (const auto& param : n.params) {
            params.push_back(fresh(param));
            m_names.bind(param, params.back());
        }
        const auto name = fresh("block");
        const bool outer = std::exchange(m_inLambda, true);
        const bool outerTry = std::exchange(m_inTry, false);
        block("const " + name + " = (" + joined(params) + ") =>", [&] {
            emit(n.body, {Into::Return, {}});
        });
        m_inLambda = outer;
        m_inTry = outerTry;
        m_locals = outerLocals;
        deliver(name, into);
    }
    template <OneOf<
        ir::Lit,
        ir::Var,
        ir::CallIndirect,
        ir::Construct,
        ir::MakeTuple,
        ir::MakeList,
        ir::FieldGet> Node>
    auto write(const Node& n, const Into& into) -> void {
        deliver(simple(n), into);
    }
    template <Unsupported Node>
    auto write(const Node& n, const Into&) -> void {
        unsupported(described(n), kTarget);
    }

    auto deliver(const std::string& text, const Into& into) -> void {
        switch (into.kind) {
            case Into::Return: line("return " + text + ";"); return;
            case Into::Assign: line(into.name + " = " + text + ";"); return;
            case Into::Nowhere: line(text + ";"); return;
        }
    }

    std::unordered_map<std::string, std::string> m_functions;
    Names<std::string> m_names;
    std::vector<Local*> m_locals;
    std::string m_out;
    std::size_t m_depth = 0;
    std::size_t m_count = 0;
    // The function being written, and whether it calls itself last.
    std::string m_self;
    bool m_loops = false;
    bool m_inLambda = false;
    // Whether it is in the body of a `trying`.
    bool m_inTry = false;
};

class JavaScript : public Backend {
public:
    auto name() const -> std::string override {
        return kTarget;
    }
    auto intrinsics() const -> const std::set<std::string>& override {
        static const auto defined = intrinsicsIn(kJavaScriptRuntime);
        return defined;
    }
    auto emit(const WholeProgram& program, const std::string& stem) const -> Files override {
        return {{stem + ".mjs", Emitter(program).text()}, {kFile, kJavaScriptRuntime}};
    }
};

} // namespace

auto javaScriptBackend() -> const Backend& {
    static const JavaScript backend;
    return backend;
}

} // namespace kex::backend
