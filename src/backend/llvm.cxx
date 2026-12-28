// The native backend: a whole program as one LLVM IR file, beside the runtime
// it is compiled and linked with (runtime/native/kex_runtime.cxx, which says how
// each value is kept):
//
//   clang -O2 -std=c++20 -Wno-override-module fact.ll kex_runtime.cxx $(pkg-config --cflags --libs gmp) -o fact
//
// Every value is an `i64`. Functions have the `tailcc` convention, so a call in
// tail position never grows the stack, whatever its arguments are.
#include "emitting.hxx"

#include "../ir/clone.hxx"
#include "../ir/walk.hxx"
#include "generated_runtimes.hxx"

#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <set>

namespace kex::backend {

namespace {

using ir::Expr;
using ir::ExprPtr;
using ir::LitKind;
using ir::Op;
using ir::PatKind;
using ir::Pattern;

constexpr const char* kFile = "kex_runtime.cxx";
constexpr const char* kTarget = "native";

// The bytes of `text` between LLVM's quotes.
auto escaped(const std::string& text) -> std::string {
    std::string out;
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x20 || byte >= 0x7f || c == '"' || c == '\\') {
            char hex[4];
            std::snprintf(hex, sizeof hex, "\\%02X", byte);
            out += hex;
        } else {
            out += c;
        }
    }
    return out;
}

// A small integer is kept as twice itself and one (kex_runtime.cxx).
auto small(std::int64_t value) -> std::string {
    return std::to_string(static_cast<std::int64_t>(static_cast<std::uint64_t>(value) * 2 + 1));
}

class Emitter {
public:
    explicit Emitter(const WholeProgram& program) {
        for (const auto& function : program.functions) {
            emitFunction(function);
        }
        m_functions += "\ndefine i32 @main(i32 %argc, ptr %argv) {\n"
                       "  call void @kex_start()\n" +
                       atomSetup() + "  %result = call tailcc i64 " + symbol(program.main, 0) +
                       "()\n"
                       "  call void @kex_finish()\n"
                       "  ret i32 0\n}\n";
    }

    auto text() const -> std::string {
        std::string out = "; Compile with: clang -O2 -std=c++20 -Wno-override-module <this file> " +
                          std::string(kFile) + " $(pkg-config --cflags --libs gmp)\n\n" +
                          m_globals + "\n";
        for (const auto& declaration : m_declarations) {
            out += "declare " + declaration + "\n";
        }
        return out + m_functions;
    }

private:
    static auto symbol(const std::string& name, int arity) -> std::string {
        return "@\"" + escaped(name) + "/" + std::to_string(arity) + "\"";
    }

    // ── Writing ─────────────────────────────────────────────────────────────

    auto fresh() -> std::string {
        return "%v" + std::to_string(m_count++);
    }
    auto label() -> std::string {
        return "l" + std::to_string(m_count++);
    }
    auto line(const std::string& text) -> void {
        m_out += "  " + text + "\n";
    }
    auto open(const std::string& name) -> void {
        m_out += name + ":\n";
        m_block = name;
        m_ended = false;
    }
    // The block's last instruction; what is written after it is never reached.
    auto end(const std::string& text) -> void {
        line(text);
        m_ended = true;
    }

    // A call of a function of the runtime.
    auto runtime(const std::string& name, const std::vector<std::string>& args) -> std::string {
        std::string types;
        std::string given;
        for (const auto& arg : args) {
            types += types.empty() ? "i64" : ", i64";
            given += (given.empty() ? "i64 " : ", i64 ") + arg;
        }
        m_declarations.insert("i64 @" + name + "(" + types + ")");
        const auto result = fresh();
        line(result + " = call i64 @" + name + "(" + given + ")");
        return result;
    }

    // Whether the runtime says so: a function of it that answers `true` or `false`.
    auto test(const std::string& name, const std::vector<std::string>& args) -> std::string {
        return isTrue(runtime(name, args));
    }
    auto same(const std::string& a, const std::string& b) -> std::string {
        const auto result = fresh();
        line(result + " = icmp eq i64 " + a + ", " + b);
        return result;
    }
    auto isTrue(const std::string& value) -> std::string {
        return same(value, atom("true"));
    }
    // A condition as a Bool.
    auto truth(const std::string& condition) -> std::string {
        const auto yes = atom("true");
        const auto no = atom("false");
        const auto result = fresh();
        line(result + " = select i1 " + condition + ", i64 " + yes + ", i64 " + no);
        return result;
    }

    // ── Constants ───────────────────────────────────────────────────────────

    // An atom is one object in the whole program, found when it starts.
    auto atom(const std::string& name) -> std::string {
        const auto [found, added] =
            m_atoms.emplace(name, "@atom." + std::to_string(m_atoms.size()));
        if (added) {
            m_globals += found->second + " = internal global i64 0 ; " + escaped(name) + "\n";
        }
        const auto result = fresh();
        line(result + " = load i64, ptr " + found->second);
        return result;
    }

    auto atomSetup() -> std::string {
        std::string out;
        for (const auto& [name, global] : m_atoms) {
            const auto value = fresh();
            out += "  " + value + " = call i64 @kex_atom(ptr " + bytes(name) + ", i64 " +
                   std::to_string(name.size()) + ")\n";
            out += "  store i64 " + value + ", ptr " + global + "\n";
        }
        m_declarations.insert("i64 @kex_atom(ptr, i64)");
        m_declarations.insert("void @kex_start()");
        m_declarations.insert("void @kex_finish()");
        return out;
    }

    auto bytes(const std::string& text) -> std::string {
        const auto name = "@bytes." + std::to_string(m_count++);
        m_globals += name + " = private constant [" + std::to_string(text.size()) + " x i8] c\"" +
                     escaped(text) + "\"\n";
        return name;
    }

    auto literal(const ir::Lit& l) -> std::string {
        switch (l.kind) {
            case LitKind::Int: {
                // 18 digits always fit in the 63 bits of a small one.
                if (l.text.size() <= 18) {
                    return small(std::stoll(l.text));
                }
                return ofBytes("kex_integer", l.text);
            }
            case LitKind::String: return ofBytes("kex_string", l.text);
            case LitKind::Bool: return atom(l.boolValue ? "true" : "false");
            case LitKind::None: return atom("None");
            case LitKind::Atom: return atom(l.text);
            case LitKind::Float: unsupported("a Float", kTarget);
            case LitKind::Char: unsupported("a Char", kTarget);
            case LitKind::EmptyMap: return atom("#{}");
        }
        return "0";
    }

    auto ofBytes(const std::string& constructor, const std::string& text) -> std::string {
        m_declarations.insert("i64 @" + constructor + "(ptr, i64)");
        const auto result = fresh();
        line(
            result + " = call i64 @" + constructor + "(ptr " + bytes(text) + ", i64 " +
            std::to_string(text.size()) + ")");
        return result;
    }

    // ── Functions ───────────────────────────────────────────────────────────

    // Writes one function; `body` writes what is in it.
    auto define(
        const std::string& name,
        const std::vector<std::string>& params,
        const std::function<void()>& body) -> void {
        std::string outer;
        std::swap(outer, m_out);
        const auto outerBlock = m_block;
        const bool outerEnded = m_ended;
        open("entry");
        body();
        std::string given;
        for (const auto& param : params) {
            given += (given.empty() ? "i64 " : ", i64 ") + param;
        }
        m_functions +=
            "\ndefine internal tailcc i64 " + name + "(" + given + ") {\n" + m_out + "}\n";
        std::swap(outer, m_out);
        m_block = outerBlock;
        m_ended = outerEnded;
    }

    auto emitFunction(const ir::FunDef& function) -> void {
        const Names::Scope scope(m_names);
        std::vector<std::string> params;
        for (int i = 0; i < function.arity; i++) {
            params.push_back("%p" + std::to_string(i));
        }
        define(symbol(function.name, function.arity), params, [&] {
            choose(params, clausesOf(function), nullptr);
        });
    }

    // Where the ways through a choice meet, with the value each brings. None,
    // where the value is the function's: every way returns it.
    struct Join {
        std::string label;
        std::vector<std::pair<std::string, std::string>> values;
    };

    auto
    choose(const std::vector<std::string>& subjects, const std::vector<Clause>& clauses, Join* join)
        -> void {
        for (const auto& clause : clauses) {
            const Names::Scope scope(m_names);
            const auto next = label();
            for (std::size_t i = 0; i < subjects.size(); i++) {
                take(*(*clause.patterns)[i], subjects[i], next);
            }
            if (*clause.guard && **clause.guard) {
                require(isTrue(value(**clause.guard)), next);
            }
            emit(*clause.body, join);
            open(next);
        }
        m_declarations.insert("void @kex_no_clause() noreturn");
        line("call void @kex_no_clause()");
        end("unreachable");
    }

    // Goes on only where `condition` holds, else at `otherwise`.
    auto require(const std::string& condition, const std::string& otherwise) -> void {
        const auto on = label();
        end("br i1 " + condition + ", label %" + on + ", label %" + otherwise);
        open(on);
    }

    // The value at `index` of what a tagged value, a tuple, a cell or a closure
    // holds.
    auto part(const std::string& value, std::size_t index) -> std::string {
        return runtime("kex_part", {value, std::to_string(index)});
    }

    // Goes to `next` where `pattern` does not take `value`; binds its names.
    auto take(const Pattern& pattern, const std::string& subject, const std::string& next) -> void {
        if (!pattern.alias.empty()) {
            m_names.bind(pattern.alias, subject);
        }
        switch (pattern.kind) {
            case PatKind::Wild: return;
            case PatKind::Var: m_names.bind(pattern.name, subject); return;
            case PatKind::Lit:
                require(
                    test(
                        "kex_equal",
                        {subject, literal({pattern.litKind, pattern.litText, pattern.litBool})}),
                    next);
                return;
            case PatKind::Construct:
                if (pattern.args.empty()) {
                    require(same(subject, atom(pattern.tag)), next);
                    return;
                }
                require(
                    test(
                        "kex_is_tagged",
                        {subject, atom(pattern.tag), std::to_string(pattern.args.size())}),
                    next);
                // The tag is the first part.
                for (std::size_t i = 0; i < pattern.args.size(); i++) {
                    takePart(*pattern.args[i], subject, i + 1, next);
                }
                return;
            case PatKind::Tuple:
                require(test("kex_is_tuple", {subject, std::to_string(pattern.args.size())}), next);
                for (std::size_t i = 0; i < pattern.args.size(); i++) {
                    takePart(*pattern.args[i], subject, i, next);
                }
                return;
            case PatKind::List: {
                if (pattern.ofString) {
                    unsupported("a pattern that takes a String apart", kTarget);
                }
                auto rest = subject;
                for (const auto& element : pattern.args) {
                    require(test("kex_is_cons", {rest}), next);
                    takePart(*element, rest, 0, next);
                    rest = part(rest, 1);
                }
                if (pattern.rest) {
                    take(*pattern.rest, rest, next);
                } else {
                    require(same(rest, atom("[]")), next);
                }
                return;
            }
        }
    }

    auto takePart(
        const Pattern& pattern,
        const std::string& whole,
        std::size_t index,
        const std::string& next) -> void {
        if (pattern.kind != PatKind::Wild || !pattern.alias.empty()) {
            take(pattern, part(whole, index), next);
        }
    }

    // ── Expressions ─────────────────────────────────────────────────────────

    auto values(const std::vector<ExprPtr>& args) -> std::vector<std::string> {
        std::vector<std::string> out;
        for (const auto& arg : args) {
            out.push_back(value(arg));
        }
        return out;
    }

    static auto given(const std::vector<std::string>& args) -> std::string {
        std::string out;
        for (const auto& arg : args) {
            out += (out.empty() ? "i64 " : ", i64 ") + arg;
        }
        return out;
    }

    // An object of the runtime's kind `constructor`, holding `parts`.
    auto object(const std::string& constructor, const std::vector<std::string>& parts)
        -> std::string {
        const auto made = runtime(constructor, {std::to_string(parts.size())});
        for (std::size_t i = 0; i < parts.size(); i++) {
            m_declarations.insert("void @kex_set_part(i64, i64, i64)");
            line(
                "call void @kex_set_part(i64 " + made + ", i64 " + std::to_string(i) + ", i64 " +
                parts[i] + ")");
        }
        return made;
    }

    // `e`'s value, computed here.
    auto value(const ExprPtr& e) -> std::string {
        if (auto simple = simpleValue(*e)) {
            return *simple;
        }
        Join join{label(), {}};
        emit(e, &join);
        open(join.label);
        if (join.values.empty()) {
            // Every way left the function.
            end("unreachable");
            open(label());
            return "0";
        }
        const auto result = fresh();
        std::string ways;
        for (const auto& [from, brought] : join.values) {
            ways += (ways.empty() ? "[ " : ", [ ") + brought + ", %" + from + " ]";
        }
        line(result + " = phi i64 " + ways);
        return result;
    }

    // Passes `text` on: to where the ways meet, or out of the function.
    auto deliver(const std::string& text, Join* join) -> void {
        if (m_ended) {
            return;
        }
        if (join) {
            join->values.emplace_back(m_block, text);
            end("br label %" + join->label);
        } else {
            end("ret i64 " + text);
        }
    }

    // An expression with no choices in it; nothing for one with.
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
    auto simple(const ir::Call& n) -> std::string {
        const auto args = values(n.args);
        if (n.module == kIntrinsic) {
            return runtime("kex_" + intrinsicIdentifier(n.name), args);
        }
        const auto result = fresh();
        line(result + " = call tailcc i64 " + symbol(n.name, n.arity) + "(" + given(args) + ")");
        return result;
    }
    auto simple(const ir::CallIndirect& n) -> std::string {
        const auto [code, args] = indirect(n);
        const auto result = fresh();
        line(result + " = call tailcc i64 " + code + "(" + args + ")");
        return result;
    }
    auto simple(const ir::Construct& n) -> std::string {
        if (n.args.empty()) {
            return atom(n.tag);
        }
        auto parts = values(n.args);
        parts.insert(parts.begin(), atom(n.tag));
        return object("kex_tagged", parts);
    }
    auto simple(const ir::MakeTuple& n) -> std::string {
        return object("kex_tuple", values(n.elements));
    }
    auto simple(const ir::MakeList& n) -> std::string {
        const auto elements = values(n.elements);
        auto list = n.rest ? value(*n.rest) : atom("[]");
        for (auto at = elements.rbegin(); at != elements.rend(); ++at) {
            list = runtime("kex_cons", {*at, list});
        }
        return list;
    }
    auto simple(const ir::FieldGet& n) -> std::string {
        return part(value(n.record), static_cast<std::size_t>(n.position - 1));
    }
    auto simple(const ir::Lambda& n) -> std::string {
        return closure(n);
    }
    // Every value is kept so that it says what it is, whatever its type.
    auto simple(const ir::Convert& n) -> std::optional<std::string> {
        return simpleValue(*n.value);
    }
    template <OneOf<ir::Let, ir::Seq, ir::Match, ir::Return> Node>
    auto simple(const Node&) -> std::nullopt_t {
        return std::nullopt;
    }
    template <Unsupported Node>
    auto simple(const Node& n) -> std::nullopt_t {
        unsupported(described(n), kTarget);
    }

    auto simple(const ir::Intrinsic& n) -> std::optional<std::string> {
        const auto call = [&](const std::string& name) { return runtime(name, values(n.args)); };
        switch (n.op) {
            case Op::And:
            case Op::Or:
            case Op::Both:
            case Op::Either: return std::nullopt;
            case Op::Add: return call("kex_add");
            case Op::Sub: return call("kex_sub");
            case Op::Mul: return call("kex_mul");
            case Op::Neg: return call("kex_neg");
            case Op::Quot: return call("kex_quot");
            case Op::Mod: return call("kex_rem");
            case Op::SameNumber:
            case Op::Eq: return call("kex_equal");
            case Op::OtherNumber:
            case Op::Neq: return call("kex_unequal");
            case Op::Lt: return call("kex_less");
            case Op::Gt: return call("kex_greater");
            case Op::Lte: return call("kex_at_most");
            case Op::Gte: return call("kex_at_least");
            case Op::Not: return call("kex_not");
            case Op::Join: return runtime("kex_join", {object("kex_tuple", values(n.args))});
            case Op::TupleSize: return call("kex_tuple_size");
            case Op::Div: unsupported("a division of Floats", kTarget);
            case Op::Pow: unsupported("`^`", kTarget);
            case Op::IsInteger:
            case Op::IsNumber: return call("kex_is_integer"); // no Floats yet
            case Op::IsString: return call("kex_is_string");
            case Op::IsBool: {
                const auto tested = value(n.args[0]);
                const auto either = fresh();
                const auto yes = same(tested, atom("true"));
                const auto no = same(tested, atom("false"));
                line(either + " = or i1 " + yes + ", " + no);
                return truth(either);
            }
            case Op::IsFunction: return call("kex_is_function");
            case Op::IsAtom: return call("kex_is_atom");
            case Op::IsList: return call("kex_is_list");
            case Op::IsMap: {
                const auto tested = value(n.args[0]);
                return truth(same(tested, atom("#{}"))); // the only one yet
            }
            case Op::IsTuple: return call("kex_is_any_tuple");
            case Op::TakesArguments: return call("kex_takes_arguments");
            case Op::IsTagged: {
                const auto tested = value(n.args[0]);
                const auto shape = shapeOf(n, kTarget);
                return runtime(
                    "kex_is_tagged", {tested, atom(shape.tag), std::to_string(shape.fields)});
            }
            // No program has such a value yet.
            case Op::IsFloat:
            case Op::IsProcess:
            case Op::IsReference: (void)value(n.args[0]); return atom("false");
        }
        return std::nullopt;
    }

    // The code of a function value, checked to take these arguments, and the
    // arguments with the value itself first: its code reads what it captured.
    auto indirect(const ir::CallIndirect& call) -> std::pair<std::string, std::string> {
        auto args = values(call.args);
        const auto callee = value(call.callee);
        m_declarations.insert("ptr @kex_code(i64, i64)");
        const auto code = fresh();
        line(
            code + " = call ptr @kex_code(i64 " + callee + ", i64 " + std::to_string(args.size()) +
            ")");
        args.insert(args.begin(), callee);
        return {code, given(args)};
    }

    auto closure(const ir::Lambda& lambda) -> std::string {
        std::set<std::string> free;
        ir::collectFree(*lambda.body, {lambda.params.begin(), lambda.params.end()}, free);
        std::vector<std::string> captured;
        for (const auto& name : free) {
            captured.push_back(value(ir::var(name)));
        }
        const auto name = "@block." + std::to_string(m_count++);
        std::vector<std::string> params{"%self"};
        for (std::size_t i = 0; i < lambda.params.size(); i++) {
            params.push_back("%p" + std::to_string(i));
        }
        const Names::Scope scope(m_names);
        const bool outer = std::exchange(m_inLambda, true);
        define(name, params, [&] {
            for (std::size_t i = 0; i < lambda.params.size(); i++) {
                m_names.bind(lambda.params[i], params[i + 1]);
            }
            std::size_t at = 0;
            for (const auto& variable : free) {
                m_names.bind(variable, part("%self", 2 + at++));
            }
            emit(lambda.body, nullptr);
        });
        m_inLambda = outer;
        // Its code and how many arguments that takes come first.
        const auto code = fresh();
        line(code + " = ptrtoint ptr " + name + " to i64");
        captured.insert(captured.begin(), {code, std::to_string(lambda.params.size())});
        return object("kex_closure", captured);
    }

    // `e`, its value passed on by `deliver`.
    auto emit(const ExprPtr& e, Join* join) -> void {
        std::visit([&](const auto& n) { write(n, join); }, e->node);
    }

    auto write(const ir::Let& n, Join* join) -> void {
        const Names::Scope scope(m_names);
        std::string bound;
        {
            const Names::Scope inner(m_names);
            bound = value(n.value);
        }
        m_names.bind(n.name, bound);
        emit(n.body, join);
    }
    auto write(const ir::Convert& n, Join* join) -> void {
        emit(n.value, join);
    }
    auto write(const ir::Seq& n, Join* join) -> void {
        for (const auto& expression : n.exprs) {
            if (&expression == &n.exprs.back()) {
                emit(expression, join);
            } else {
                (void)value(expression);
            }
        }
    }
    auto write(const ir::Match& n, Join* join) -> void {
        choose(values(n.subjects), clausesOf(n), join);
    }
    auto write(const ir::Return& n, Join*) -> void {
        if (m_inLambda) {
            unsupported("a `return` in a block", kTarget);
        }
        emit(n.value, nullptr);
    }
    auto write(const ir::Intrinsic& n, Join* join) -> void {
        const auto both = connective(n.op);
        if (!both) {
            deliver(*simple(n), join);
            return;
        }
        const auto left = isTrue(value(n.args[0]));
        const auto right = label();
        const auto known = label();
        end("br i1 " + left + ", label %" + (*both ? right : known) + ", label %" +
            (*both ? known : right));
        open(right);
        emit(n.args[1], join);
        open(known);
        deliver(atom(*both ? "false" : "true"), join);
    }
    auto write(const ir::Call& n, Join* join) -> void {
        if (join || !n.module.empty()) {
            deliver(simple(n), join);
            return;
        }
        tail(symbol(n.name, n.arity), given(values(n.args)));
    }
    auto write(const ir::CallIndirect& n, Join* join) -> void {
        if (join) {
            deliver(simple(n), join);
            return;
        }
        const auto [code, args] = indirect(n);
        tail(code, args);
    }
    template <OneOf<
        ir::Lit,
        ir::Var,
        ir::Construct,
        ir::MakeTuple,
        ir::MakeList,
        ir::FieldGet,
        ir::Lambda> Node>
    auto write(const Node& n, Join* join) -> void {
        deliver(simple(n), join);
    }
    template <Unsupported Node>
    auto write(const Node& n, Join*) -> void {
        unsupported(described(n), kTarget);
    }

    auto tail(const std::string& code, const std::string& args) -> void {
        const auto result = fresh();
        line(result + " = musttail call tailcc i64 " + code + "(" + args + ")");
        end("ret i64 " + result);
    }

    Names m_names;
    std::string m_globals;
    std::set<std::string> m_declarations;
    std::string m_functions;
    std::map<std::string, std::string> m_atoms;
    // The function being written, the block in it, and whether that has ended.
    std::string m_out;
    std::string m_block;
    bool m_ended = false;
    bool m_inLambda = false;
    std::size_t m_count = 0;
};

class Native : public Backend {
public:
    auto name() const -> std::string override {
        return kTarget;
    }
    auto intrinsics() const -> const std::set<std::string>& override {
        static const auto defined = intrinsicsIn(kNativeRuntime);
        return defined;
    }
    auto emit(const WholeProgram& program, const std::string& stem) const -> Files override {
        return {{stem + ".ll", Emitter(program).text()}, {kFile, kNativeRuntime}};
    }
};

} // namespace

auto nativeBackend() -> const Backend& {
    static const Native backend;
    return backend;
}

} // namespace kex::backend
