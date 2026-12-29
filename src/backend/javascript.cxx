// The JavaScript backend: a whole program as one ES module, beside the runtime
// it imports (runtime/js/kex_runtime.mjs, which says how each value is kept).
#include "names.hxx"
#include "whole_program.hxx"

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

class Emitter {
public:
    explicit Emitter(const WholeProgram& program) {
        for (const auto& function : program.functions) {
            m_functions.emplace(key(function.name, function.arity), fresh(function.name));
        }
        for (const auto& function : program.functions) {
            emitFunction(function);
        }
        m_out += "\nkex.start(" + m_functions.at(key(program.main, 0)) + ");\n";
    }

    auto text() const -> std::string {
        return "import * as kex from \"./" + std::string(kFile) + "\";\n" + m_out;
    }

private:
    // Where an expression's value goes.
    struct Into {
        enum Kind { Return, Assign, Nowhere } kind;
        std::string name;
    };
    static constexpr const char* kTarget = "JavaScript";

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
        const Names::Scope scope(m_names);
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
        std::vector<Clause> clauses;
        for (const auto& clause : function.clauses) {
            clauses.push_back({&clause.params, &clause.guard, &clause.body});
        }
        choose(subjects, clauses, {Into::Return, {}});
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

    struct Clause {
        const std::vector<ir::PatternPtr>* patterns;
        const std::optional<ExprPtr>* guard;
        const ExprPtr* body;
    };

    // The first clause that takes `subjects`, constants all of them.
    auto choose(
        const std::vector<std::string>& subjects,
        const std::vector<Clause>& clauses,
        const Into& into) -> void {
        const auto done = "chosen$" + std::to_string(m_count++);
        block(into.kind == Into::Return ? "" : done + ":", [&] {
            for (const auto& clause : clauses) {
                const Names::Scope scope(m_names);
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
            line("kex.noClause();");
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
                const auto text = literal({pattern.litKind, pattern.litText, pattern.litBool});
                tests.push_back(path + " === " + text);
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
                    unsupported("a pattern that takes a String apart", kTarget);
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
            case LitKind::Float: unsupported("a Float", kTarget);
            case LitKind::Char: unsupported("a Char", kTarget);
            case LitKind::EmptyMap: return "kex.emptyMap";
        }
        return "undefined";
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
            const auto* name = m_names.find(variable->name);
            if (!name) {
                unsupported("the name `" + variable->name + "` here", kTarget);
            }
            return *name;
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
            [&](const auto& n) -> std::optional<std::string> {
                using T = std::decay_t<decltype(n)>;
                if constexpr (std::is_same_v<T, ir::Lit>) {
                    return literal(n);
                } else if constexpr (std::is_same_v<T, ir::Var>) {
                    const auto* name = m_names.find(n.name);
                    if (!name) {
                        unsupported("the name `" + n.name + "` here", kTarget);
                    }
                    return *name;
                } else if constexpr (std::is_same_v<T, ir::Intrinsic>) {
                    if (connective(n.op)) {
                        return std::nullopt;
                    }
                    if (isTypeTest(n.op)) {
                        return typeTest(n);
                    }
                    return "kex." + std::string(operation(n.op)) + "(" + joined(values(n.args)) +
                           ")";
                } else if constexpr (std::is_same_v<T, ir::Call>) {
                    if (n.module == kIntrinsic) {
                        return "kex." + intrinsicIdentifier(n.name) + "(" + joined(values(n.args)) +
                               ")";
                    }
                    return m_functions.at(key(n.name, n.arity)) + "(" + joined(values(n.args)) +
                           ")";
                } else if constexpr (std::is_same_v<T, ir::CallIndirect>) {
                    auto args = values(n.args);
                    args.insert(args.begin(), value(n.callee));
                    return "kex.apply(" + joined(args) + ")";
                } else if constexpr (std::is_same_v<T, ir::Construct>) {
                    return n.args.empty() ? atom(n.tag)
                                          : "new kex.Tagged(" + quoted(n.tag) + ", [" +
                                                joined(values(n.args)) + "])";
                } else if constexpr (std::is_same_v<T, ir::MakeTuple>) {
                    return "[" + joined(values(n.elements)) + "]";
                } else if constexpr (std::is_same_v<T, ir::MakeList>) {
                    const auto elements = values(n.elements);
                    std::string list = n.rest ? value(*n.rest) : "kex.nil";
                    for (auto at = elements.rbegin(); at != elements.rend(); ++at) {
                        list = "new kex.Cons(" + *at + ", " + list + ")";
                    }
                    return list;
                } else if constexpr (std::is_same_v<T, ir::FieldGet>) {
                    return "kex.field(" + value(n.record) + ", " + std::to_string(n.position) + ")";
                } else {
                    return std::nullopt;
                }
            },
            e.node);
    }

    // Whether the first operand is held as a value of that type is.
    auto typeTest(const ir::Intrinsic& test) -> std::string {
        const auto tested = value(test.args[0]);
        switch (test.op) {
            case Op::IsInteger:
            case Op::IsNumber: return "kex.isInteger(" + tested + ")"; // no Floats yet
            case Op::IsString: return "typeof " + tested + " === \"string\"";
            case Op::IsBool: return "typeof " + tested + " === \"boolean\"";
            case Op::IsAtom: return "kex.isAtom(" + tested + ")";
            case Op::IsList: return "kex.isList(" + tested + ")";
            case Op::IsMap: return tested + " === kex.emptyMap"; // the only one yet
            case Op::IsTuple: return "kex.isAnyTuple(" + tested + ")";
            case Op::IsFunction: return "typeof " + tested + " === \"function\"";
            case Op::TakesArguments:
                return "kex.takesArguments(" + tested + ", " + value(test.args[1]) + ")";
            case Op::IsTagged: {
                const auto shape = shapeOf(test, kTarget);
                return "kex.isTagged(" + tested + ", " + quoted(shape.tag) + ", " +
                       std::to_string(shape.fields) + ")";
            }
            // No program has such a value yet.
            default: return "false";
        }
    }

    static auto operation(Op op) -> const char* {
        switch (op) {
            case Op::Add: return "add";
            case Op::Sub: return "sub";
            case Op::Mul: return "mul";
            case Op::Neg: return "neg";
            case Op::Quot: return "quot";
            case Op::Mod: return "rem";
            case Op::SameNumber:
            case Op::Eq: return "equal";
            case Op::OtherNumber:
            case Op::Neq: return "unequal";
            case Op::Lt: return "less";
            case Op::Gt: return "greater";
            case Op::Lte: return "atMost";
            case Op::Gte: return "atLeast";
            case Op::Not: return "not";
            case Op::Join: return "join";
            case Op::TupleSize: return "tupleSize";
            case Op::Div: unsupported("a division of Floats", kTarget);
            case Op::Pow: unsupported("`^`", kTarget);
            default: unsupported("this operation", kTarget);
        }
    }

    auto emit(const ExprPtr& e, const Into& into) -> void {
        if (const auto* let = std::get_if<ir::Let>(&e->node)) {
            const Names::Scope scope(m_names);
            const auto name = fresh(let->name);
            {
                const Names::Scope inner(m_names);
                set(name, let->value);
            }
            m_names.bind(let->name, name);
            emit(let->body, into);
        } else if (const auto* sequence = std::get_if<ir::Seq>(&e->node)) {
            for (const auto& part : sequence->exprs) {
                emit(part, &part == &sequence->exprs.back() ? into : Into{Into::Nowhere, {}});
            }
        } else if (const auto* match = std::get_if<ir::Match>(&e->node)) {
            const auto subjects = values(match->subjects);
            std::vector<Clause> clauses;
            for (const auto& clause : match->clauses) {
                clauses.push_back({&clause.patterns, &clause.guard, &clause.body});
            }
            choose(subjects, clauses, into);
        } else if (const auto* op = std::get_if<ir::Intrinsic>(&e->node);
                   op && connective(op->op)) {
            const bool both = *connective(op->op);
            const auto left = value(op->args[0]);
            block("if (" + left + " === " + (both ? "true" : "false") + ")", [&] {
                emit(op->args[1], into);
            });
            block("else", [&] { deliver(both ? "false" : "true", into); });
        } else if (const auto* leave = std::get_if<ir::Return>(&e->node)) {
            if (m_inLambda) {
                unsupported("a `return` in a block", kTarget);
            }
            emit(leave->value, {Into::Return, {}});
        } else if (const auto* call = std::get_if<ir::Call>(&e->node);
                   call && into.kind == Into::Return && !m_inLambda && call->module.empty() &&
                   key(call->name, call->arity) == m_self) {
            // The arguments are this round's constants: none reads a parameter.
            const auto args = values(call->args);
            for (std::size_t i = 0; i < args.size(); i++) {
                line("p" + std::to_string(i) + " = " + args[i] + ";");
            }
            m_loops = true;
            line("continue self;");
        } else if (const auto* lambda = std::get_if<ir::Lambda>(&e->node)) {
            emitLambda(*lambda, into);
        } else if (auto simple = simpleValue(*e)) {
            deliver(*simple, into);
        } else {
            unsupported(nodeName(*e), kTarget);
        }
    }

    auto deliver(const std::string& text, const Into& into) -> void {
        switch (into.kind) {
            case Into::Return: line("return " + text + ";"); return;
            case Into::Assign: line(into.name + " = " + text + ";"); return;
            case Into::Nowhere: line(text + ";"); return;
        }
    }

    auto emitLambda(const ir::Lambda& lambda, const Into& into) -> void {
        const Names::Scope scope(m_names);
        std::vector<std::string> params;
        for (const auto& param : lambda.params) {
            params.push_back(fresh(param));
            m_names.bind(param, params.back());
        }
        const auto name = fresh("block");
        const bool outer = std::exchange(m_inLambda, true);
        block("const " + name + " = (" + joined(params) + ") =>", [&] {
            emit(lambda.body, {Into::Return, {}});
        });
        m_inLambda = outer;
        deliver(name, into);
    }

    static auto nodeName(const Expr& e) -> std::string {
        if (std::holds_alternative<ir::LetRec>(e.node)) {
            return "a loop";
        }
        if (std::holds_alternative<ir::Receive>(e.node)) {
            return "`receive`";
        }
        return "`.try` or `rescue`";
    }

    std::unordered_map<std::string, std::string> m_functions;
    Names m_names;
    std::string m_out;
    std::size_t m_depth = 0;
    std::size_t m_count = 0;
    // The function being written, and whether it calls itself last.
    std::string m_self;
    bool m_loops = false;
    bool m_inLambda = false;
};

} // namespace

auto javaScriptTarget() -> const Target& {
    static const Target target{"JavaScript", intrinsicsIn(kJavaScriptRuntime)};
    return target;
}

auto emitJavaScript(const WholeProgram& program, const std::string& stem) -> Files {
    return {{stem + ".mjs", Emitter(program).text()}, {kFile, kJavaScriptRuntime}};
}

} // namespace kex::backend
