// The native backend: a whole program as one LLVM IR file, beside the runtime
// it is compiled and linked with (runtime/native/kex_runtime.cxx, which says how
// each value is kept):
//
//   clang -O2 -std=c++20 -fno-exceptions -Wno-override-module fact.ll kex_runtime.cxx $(pkg-config --cflags --libs gmp) -lm -o fact
//
// Every value is an `i64`, but a Float where the IR says that it is one: that is
// a bare `double`. Functions have the `tailcc` convention, so a call in
// tail position never grows the stack, whatever its arguments are.
#include "emitting.hxx"

#include "../common/well_known.hxx"
#include "../common/utf8.hxx"
#include "../ir/clone.hxx"
#include "../ir/walk.hxx"
#include "generated_runtimes.hxx"

#include <algorithm>
#include <bit>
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

// Whether the program makes one, which the runtime needs PCRE2 for.
auto usesPcre2(const WholeProgram& program) -> bool {
    return program.splitsGraphemes || program.shapes.contains({"Regex.Regex", 1});
}

// A small integer is kept as twice itself and one (kex_runtime.cxx).
auto small(std::int64_t value) -> std::string {
    return std::to_string(static_cast<std::int64_t>(static_cast<std::uint64_t>(value) * 2 + 1));
}

// A value in the output: an `i64`, or a bare Float.
struct Value {
    std::string name;
    bool bare = false;

    auto typed() const -> std::string {
        return type() + (" " + name);
    }
    auto type() const -> const char* {
        return bare ? "double" : "i64";
    }
};

auto bareFloat(const std::string& text) -> Value {
    char bits[24];
    std::snprintf(
        bits, sizeof bits, "0x%016llX",
        static_cast<unsigned long long>(std::bit_cast<std::uint64_t>(floatOf(text))));
    return {bits, true};
}

// With how many arguments a function value can be called where it takes another
// number of them: `kMostArguments` in the runtime.
constexpr int kMostArguments = 6;

class Emitter {
public:
    explicit Emitter(const WholeProgram& program) {
        for (const auto& function : program.functions) {
            const auto name = symbol(function.name, function.arity);
            m_bareResults[name] = isBare(function.clauses.front().result);
            m_bareParams[name];
            for (const auto& param : function.clauses.front().params) {
                m_bareParams[name].push_back(isBare(param->proven.type));
            }
        }
        m_libraries = usesPcre2(program) ? " libpcre2-8" : "";
        for (const auto& function : program.functions) {
            emitFunction(function);
        }
        shapes(program);
        applies();
        const auto main = symbol(program.main, program.mainArity);
        const bool takesArguments = program.mainArity == 1;
        if (takesArguments) {
            m_declarations.insert("i64 @kex_arguments(i32, ptr)");
        }
        if (program.allowsMocks) {
            m_declarations.insert("void @kex_allow_mocks()");
        }
        m_functions +=
            "\ndefine i32 @main(i32 %argc, ptr %argv) {\n"
            "  call void @kex_start()\n" +
            std::string(program.allowsMocks ? "  call void @kex_allow_mocks()\n" : "") +
            constantSetup() +
            (takesArguments ? "  %args = call i64 @kex_arguments(i32 %argc, ptr %argv)\n" : "") +
            "  %result = call tailcc " + Value{"", m_bareResults.at(main)}.type() + " " + main +
            (takesArguments ? "(i64 %args)\n" : "()\n") +
            "  call void @kex_finish()\n"
            "  ret i32 0\n}\n";
    }

    auto text() const -> std::string {
        std::string out = "; Compile with: clang -O2 -std=c++20 -fno-exceptions "
                          "-Wno-override-module <this file> " +
                          std::string(kFile) + " $(pkg-config --cflags --libs gmp" + m_libraries +
                          ") -lm\n\n" + m_globals + "\n";
        for (const auto& declaration : m_declarations) {
            out += "declare " + declaration + "\n";
        }
        return out + m_functions;
    }

private:
    static auto symbol(const std::string& name, int arity) -> std::string {
        return "@\"" + escaped(name) + "/" + std::to_string(arity) + "\"";
    }

    // What the runtime is told of the program's values, to write them out: its
    // `kex_shapes`, one Shape for each.
    auto shapes(const WholeProgram& program) -> void {
        const auto text = [&](const std::string& written) {
            return "%Text { ptr " + bytes(written) + ", i64 " + std::to_string(written.size()) +
                   " }";
        };
        std::string all;
        for (const auto& [key, made] : program.shapes) {
            const auto& [tag, arity] = key;
            std::string names;
            for (const auto& field : made.shape->fields.value_or(std::vector<std::string>{})) {
                names += (names.empty() ? "" : ", ") + text(field);
            }
            const auto fields = "@fields." + std::to_string(m_count++);
            m_globals += fields + " = private constant [" +
                         std::to_string(names.empty() ? 0 : arity) + " x %Text] " +
                         (names.empty() ? "zeroinitializer" : "[" + names + "]") + "\n";
            all += (all.empty() ? "" : ", ") + std::string("%Shape { ") + text(tag) + ", i64 " +
                   std::to_string(arity) + ", " + text(made.shape->type) + ", " +
                   text(made.shape->owner) + ", " + text(made.shape->shown) + ", ptr " +
                   (made.shape->fields ? fields : "null") + ", ptr " + own(made.show, 1) +
                   ", ptr " + own(made.compare, 2) + ", ptr " + own(made.fromNumber, 2) + " }";
        }
        const auto count = std::to_string(program.shapes.size());
        m_globals = "%Text = type { ptr, i64 }\n"
                    "%Shape = type { %Text, i64, %Text, %Text, %Text, ptr, ptr, ptr, ptr }\n" +
                    m_globals + "@kex_shapes = constant [" + count + " x %Shape] " +
                    (all.empty() ? "zeroinitializer" : "[" + all + "]") +
                    "\n@kex_shape_count = constant i64 " + count +
                    "\n@kex_layouts = constant ptr " + own(program.layouts, 0) + "\n";
    }

    // A function of the program's as the runtime calls it, with C's convention.
    // One for each: values of one type have the same.
    auto own(const std::string& function, int arity) -> std::string {
        if (function.empty()) {
            return "null";
        }
        const auto name = symbol(function, arity);
        const auto [found, added] = m_own.emplace(name, "@own." + std::to_string(m_own.size()));
        if (added) {
            m_functions += forC(found->second, "", name, arity);
        }
        return found->second;
    }

    // How the runtime calls a function value with so many arguments, and the
    // code that calls the runtime where the value takes another number of them
    // (kex_call in the runtime).
    auto applies() -> void {
        std::string calls;
        for (int count = 0; count <= kMostArguments; count++) {
            const auto number = std::to_string(count);
            m_functions += forC(
                "@kex_apply" + number,
                "  %code = call ptr @kex_code(i64 %self, i64 " + number + ")\n", "%code", count);
            std::string params = "i64 %self";
            std::string parts;
            for (int i = 0; i < count; i++) {
                const auto at = std::to_string(i);
                params += ", i64 %a" + at;
                parts += "  call void @kex_set_part(i64 %args, i64 " + at + ", i64 %a" + at + ")\n";
            }
            m_functions += "\ndefine internal tailcc i64 @call." + number + "(" + params +
                           ") {\n  %args = call i64 @kex_tuple(i64 " + number + ")\n" + parts +
                           "  %result = call i64 @kex_call(i64 %self, i64 %args)\n"
                           "  ret i64 %result\n}\n";
            calls += (calls.empty() ? "ptr @call." : ", ptr @call.") + number;
        }
        m_globals += "@kex_calls = constant [" + std::to_string(kMostArguments + 1) + " x ptr] [" +
                     calls + "]\n";
        for (const auto* used :
             {"ptr @kex_code(i64, i64)", "i64 @kex_tuple(i64)", "i64 @kex_call(i64, i64)",
              "void @kex_set_part(i64, i64, i64)"}) {
            m_declarations.insert(used);
        }
    }

    // The function `name` that calls `code` after `before`, which finds the code
    // of `%self` where there is one.
    static auto
    forC(const std::string& name, const std::string& before, const std::string& code, int arity)
        -> std::string {
        std::string args = before.empty() ? "" : "i64 %self";
        for (int i = 0; i < arity; i++) {
            args += (args.empty() ? "" : ", ") + std::string("i64 %a") + std::to_string(i);
        }
        return "\ndefine " + std::string(before.empty() ? "internal " : "") + "i64 " + name + "(" +
               args + ") {\n" + before + "  %result = call tailcc i64 " + code + "(" + args +
               ")\n  ret i64 %result\n}\n";
    }

    // ── Writing ─────────────────────────────────────────────────────────────

    auto fresh() -> std::string {
        return "%v" + std::to_string(m_count++);
    }
    auto label() -> std::string {
        return "l" + std::to_string(m_count++);
    }
    // Nothing reaches what follows a block's last instruction, so it is not
    // written.
    auto line(const std::string& text) -> void {
        if (!m_ended) {
            m_out += "  " + text + "\n";
        }
    }
    // Goes on in the block `name`, if any goes there.
    auto open(const std::string& name) -> void {
        m_ended = !m_entered.contains(name);
        if (!m_ended) {
            m_out += name + ":\n";
            m_block = name;
        }
    }
    // The block's last instruction.
    auto end(const std::string& text) -> void {
        line(text);
        m_ended = true;
    }
    auto go(const std::string& to) -> void {
        enter(to);
        end("br label %" + to);
    }
    auto branch(const std::string& condition, const std::string& on, const std::string& otherwise)
        -> void {
        enter(on);
        enter(otherwise);
        end("br i1 " + condition + ", label %" + on + ", label %" + otherwise);
    }
    auto enter(const std::string& label) -> void {
        if (!m_ended) {
            m_entered.insert(label);
        }
    }

    // `value` as one that says what it is.
    auto word(const Value& value) -> std::string {
        if (!value.bare) {
            return value.name;
        }
        m_declarations.insert("i64 @kex_float(double)");
        const auto result = fresh();
        line(result + " = call i64 @kex_float(" + value.typed() + ")");
        return result;
    }
    auto words(const std::vector<Value>& values) -> std::vector<std::string> {
        std::vector<std::string> out;
        for (const auto& value : values) {
            out.push_back(word(value));
        }
        return out;
    }
    // `value`, a Float, as a bare one.
    auto bare(const Value& value) -> Value {
        if (value.bare) {
            return value;
        }
        m_declarations.insert("double @kex_float_value(i64)");
        const auto result = fresh();
        line(result + " = call double @kex_float_value(" + value.typed() + ")");
        return {result, true};
    }
    // `value` kept as its place keeps it. Only what never has a value is not yet.
    auto kept(const Value& value, bool isBare) -> Value {
        return isBare ? bare(value) : Value{word(value)};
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

    // Whether the runtime says so: a function of it that returns `true` or `false`.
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
    auto truth(const std::string& condition) -> Value {
        const auto yes = atom("true");
        const auto no = atom("false");
        const auto result = fresh();
        line(result + " = select i1 " + condition + ", i64 " + yes + ", i64 " + no);
        return {result};
    }

    // ── Constants ───────────────────────────────────────────────────────────

    // An atom is one object in the whole program, found when it starts.
    auto atom(const std::string& name) -> std::string {
        return constant("kex_atom", name);
    }

    // What the runtime's `constructor` makes of `text`: made once, when the
    // program starts, and used wherever it is written.
    auto constant(const std::string& constructor, const std::string& text) -> std::string {
        const auto [found, added] = m_constants.emplace(
            std::pair{constructor, text}, "@constant." + std::to_string(m_constants.size()));
        if (added) {
            m_globals += found->second + " = internal global i64 0 ; " + escaped(text) + "\n";
        }
        const auto result = fresh();
        line(result + " = load i64, ptr " + found->second);
        return result;
    }

    auto constantSetup() -> std::string {
        std::string out;
        for (const auto& [made, global] : m_constants) {
            const auto& [constructor, text] = made;
            const auto value = fresh();
            m_declarations.insert("i64 @" + constructor + "(ptr, i64)");
            out += "  " + value + " = call i64 @" + constructor + "(ptr " + bytes(text) + ", i64 " +
                   std::to_string(text.size()) + ")\n";
            out += "  store i64 " + value + ", ptr " + global + "\n";
        }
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

    auto literal(const ir::Lit& l) -> Value {
        switch (l.kind) {
            case LitKind::Int: {
                // 18 digits always fit in the 63 bits of a small one.
                if (l.text.size() <= 18) {
                    return {small(std::stoll(l.text))};
                }
                return {constant("kex_integer", l.text)};
            }
            case LitKind::String: return {constant("kex_string", l.text)};
            case LitKind::Bool: return {atom(l.boolValue ? "true" : "false")};
            case LitKind::None: return {atom("None")};
            case LitKind::Atom: return {atom(l.text)};
            case LitKind::Float: return bareFloat(l.text);
            case LitKind::Char:
                return {runtime("kex_char", {std::to_string(utf8::codepointOf(l.text))})};
            case LitKind::EmptyMap: return {atom("#{}")};
        }
        return {"0"};
    }

    // ── Functions ───────────────────────────────────────────────────────────

    // Writes one function; `body` writes what is in it.
    auto define(
        const std::string& name,
        const std::vector<Value>& params,
        bool bareResult,
        const std::function<void()>& body) -> void {
        std::string outer;
        std::swap(outer, m_out);
        const auto outerBlock = std::exchange(m_block, "entry");
        const bool outerEnded = std::exchange(m_ended, false);
        const bool outerBare = std::exchange(m_bareResult, bareResult);
        // None outside is entered from here.
        const auto outerLocals = std::exchange(m_locals, {});
        const auto outerTries = std::exchange(m_tries, {});
        const auto outerAllocations = std::exchange(m_allocations, {});
        body();
        m_functions += std::string("\ndefine internal tailcc ") + Value{"", bareResult}.type() +
                       " " + name + "(" + given(params) + ") {\nentry:\n" + m_allocations + m_out +
                       "}\n";
        std::swap(outer, m_out);
        m_block = outerBlock;
        m_ended = outerEnded;
        m_bareResult = outerBare;
        m_locals = outerLocals;
        m_tries = outerTries;
        m_allocations = outerAllocations;
    }

    auto emitFunction(const ir::FunDef& function) -> void {
        const Names<Value>::Scope scope(m_names);
        const auto name = symbol(function.name, function.arity);
        std::vector<Value> params;
        for (const bool isBare : m_bareParams[name]) {
            params.push_back({"%p" + std::to_string(params.size()), isBare});
        }
        define(name, params, m_bareResults.at(name), [&] {
            choose(params, clausesOf(function), nullptr);
        });
    }

    // Where the ways through a choice meet, with the value each brings. None,
    // where the value is the function's: every way returns it.
    struct Join {
        std::string label;
        std::vector<std::pair<std::string, Value>> values;
        // How many `trying` it is in.
        std::size_t tries = 0;
    };

    // A local function in scope (`calls` in emitting.hxx).
    struct Local {
        const ir::LetRec* node;
        // The names bound around it.
        Names<Value> names;
        // Its parameters, the block its body starts with, and where its value
        // goes: known once it is entered.
        std::vector<Value> params;
        std::string start;
        Join* join = nullptr;
        // How many `trying` it is in.
        std::size_t tries = 0;
        // The blocks that go to the start, with what each gives the parameters.
        std::vector<std::pair<std::string, std::vector<std::string>>> given;
    };

    // The first clause that takes `subjects`; where none does, `otherwise` says
    // what is called with the first of them.
    auto choose(
        const std::vector<Value>& subjects,
        const std::vector<Clause>& clauses,
        Join* join,
        const std::string& otherwise = "") -> void {
        for (const auto& clause : clauses) {
            const Names<Value>::Scope scope(m_names);
            const auto next = label();
            for (std::size_t i = 0; i < subjects.size(); i++) {
                take(*(*clause.patterns)[i], subjects[i], next);
            }
            if (*clause.guard && **clause.guard) {
                require(isTrue(word(value(**clause.guard))), next);
            }
            emit(*clause.body, join);
            open(next);
        }
        if (otherwise.empty()) {
            m_declarations.insert("void @kex_no_clause() noreturn");
            line("call void @kex_no_clause()");
            end("unreachable");
        } else {
            raise(otherwise, subjects.front());
        }
    }

    // Ends the block with a call of the runtime's that does not return.
    auto raise(const std::string& name, const Value& value) -> void {
        m_declarations.insert("void @" + name + "(i64) noreturn");
        line("call void @" + name + "(i64 " + word(value) + ")");
        end("unreachable");
    }

    // Goes on only where `condition` holds, else at `otherwise`.
    auto require(const std::string& condition, const std::string& otherwise) -> void {
        const auto on = label();
        branch(condition, on, otherwise);
        open(on);
    }

    // The value at `index` of what a tagged value, a tuple, a cell or a closure
    // holds.
    auto part(const std::string& value, std::size_t index) -> Value {
        return {runtime("kex_part", {value, std::to_string(index)})};
    }

    // Whether `subject` is the literal: a number where it is equal to one.
    auto isLiteral(const Value& subject, const Pattern& pattern) -> std::string {
        const ir::Lit lit{pattern.litKind, pattern.litText, pattern.litBool};
        const bool number = lit.kind == LitKind::Int || lit.kind == LitKind::Float;
        // So many digits are the same number as a Float.
        if (subject.bare && (lit.kind == LitKind::Float || lit.text.size() <= 15)) {
            return comparedBare("fcmp oeq", subject, bareFloat(lit.text));
        }
        // One value, which nothing else is equal to. So is an Integer that is
        // not too large to be kept bare.
        const bool isInteger =
            lit.kind == LitKind::Int && pattern.proven.type.kind == ir::Type::Kind::Integer;
        if (lit.kind == LitKind::Bool || lit.kind == LitKind::None || lit.kind == LitKind::Atom ||
            (isInteger && lit.text.size() <= 15)) {
            return same(word(subject), word(literal(lit)));
        }
        return test(
            number && pattern.proven.type.kind != ir::Type::Kind::Integer ? "kex_same_number"
                                                                          : "kex_equal",
            {word(subject), word(literal(lit))});
    }

    // Goes to `next` where `pattern` does not take `value`; binds its names.
    auto take(const Pattern& pattern, const Value& value, const std::string& next) -> void {
        if (!pattern.alias.empty()) {
            m_names.bind(pattern.alias, value);
        }
        // A Float has no parts, and is asked only for a number.
        const auto& subject = value.name;
        switch (pattern.kind) {
            case PatKind::Wild: return;
            case PatKind::Var: m_names.bind(pattern.name, value); return;
            case PatKind::Lit: require(isLiteral(value, pattern), next); return;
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
                    takeString(pattern, subject, next);
                    return;
                }
                auto rest = subject;
                for (const auto& element : pattern.args) {
                    require(test("kex_is_cons", {rest}), next);
                    takePart(*element, rest, 0, next);
                    rest = part(rest, 1).name;
                }
                if (pattern.rest) {
                    take(*pattern.rest, {rest}, next);
                } else {
                    require(same(rest, atom("[]")), next);
                }
                return;
            }
        }
    }

    // The first characters of a String, and what follows them.
    auto takeString(const Pattern& pattern, const std::string& string, const std::string& next)
        -> void {
        const auto count = std::to_string(pattern.args.size());
        require(
            test(pattern.rest ? "kex_has_characters" : "kex_is_characters", {string, count}), next);
        for (std::size_t i = 0; i < pattern.args.size(); i++) {
            take(*pattern.args[i], {runtime("kex_char_at", {string, std::to_string(i)})}, next);
        }
        if (pattern.rest) {
            take(*pattern.rest, {runtime("kex_after_characters", {string, count})}, next);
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

    auto values(const std::vector<ExprPtr>& args) -> std::vector<Value> {
        std::vector<Value> out;
        for (const auto& arg : args) {
            out.push_back(value(arg));
        }
        return out;
    }

    static auto given(const std::vector<Value>& args) -> std::string {
        std::string out;
        for (const auto& arg : args) {
            out += (out.empty() ? "" : ", ") + arg.typed();
        }
        return out;
    }
    // For the function `name`.
    auto givenTo(const std::string& name, std::vector<Value> args) -> std::string {
        const auto& isBare = m_bareParams.at(name);
        for (std::size_t i = 0; i < args.size(); i++) {
            args[i] = kept(args[i], isBare[i]);
        }
        return given(args);
    }
    // The symbol of the function `call` calls.
    auto called(const ir::Call& call) const -> std::string {
        const auto name = symbol(call.name, call.arity);
        if (!m_bareResults.contains(name)) {
            unsupportedCall(kTarget);
        }
        return name;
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
    auto value(const ExprPtr& e) -> Value {
        if (auto simple = simpleValue(*e)) {
            return *simple;
        }
        Join join{label(), {}, m_tries.size()};
        emit(e, &join);
        // Only one way comes here, and it was the last: it goes on.
        const auto last = "  br label %" + join.label + "\n";
        if (join.values.size() == 1 && m_ended && m_out.ends_with(last)) {
            m_out.erase(m_out.size() - last.size());
            m_ended = false;
            return join.values.front().second;
        }
        open(join.label);
        if (join.values.empty()) {
            // Every way left the function.
            return {"0"};
        }
        // A way that never has a value brings no Float where the others do.
        const bool isBare =
            std::ranges::any_of(join.values, [](const auto& way) { return way.second.bare; });
        const Value result{fresh(), isBare};
        std::string ways;
        for (const auto& [from, brought] : join.values) {
            ways += (ways.empty() ? "[ " : ", [ ") +
                    (brought.bare == isBare ? brought.name : "poison") + ", %" + from + " ]";
        }
        line(result.name + " = phi " + result.type() + " " + ways);
        return result;
    }

    // Passes `value` on: to where the ways meet, or out of the function.
    auto deliver(const Value& value, Join* join) -> void {
        if (m_ended) {
            return;
        }
        if (join) {
            leaveTries(join->tries);
            join->values.emplace_back(m_block, value);
            go(join->label);
        } else {
            const auto result = kept(value, m_bareResult).typed();
            leaveTries(0);
            end("ret " + result);
        }
    }

    // Goes out of every `trying` but the first `kept` of those it is in.
    auto leaveTries(std::size_t kept) -> void {
        if (m_tries.size() > kept) {
            m_declarations.insert("void @kex_try_end(ptr)");
            line("call void @kex_try_end(ptr " + m_tries[kept] + ")");
        }
    }

    // An expression with no choices in it; nothing for one with.
    auto simpleValue(const Expr& e) -> std::optional<Value> {
        return std::visit([&](const auto& n) -> std::optional<Value> { return simple(n); }, e.node);
    }

    auto simple(const ir::Lit& n) -> Value {
        return literal(n);
    }
    auto simple(const ir::Var& n) -> Value {
        return nameOf(n, m_names, kTarget);
    }
    auto simple(const ir::Call& n) -> std::optional<Value> {
        if (localOf(n)) {
            return std::nullopt;
        }
        if (n.module == kIntrinsic) {
            return Value{runtime("kex_" + intrinsicIdentifier(n.name), words(values(n.args)))};
        }
        const auto name = called(n);
        const auto args = givenTo(name, values(n.args));
        const Value result{fresh(), m_bareResults.at(name)};
        line(result.name + " = call tailcc " + result.type() + " " + name + "(" + args + ")");
        return result;
    }
    auto simple(const ir::CallIndirect& n) -> Value {
        const auto [code, args] = indirect(n);
        const auto result = fresh();
        line(result + " = call tailcc i64 " + code + "(" + args + ")");
        return {result};
    }
    auto simple(const ir::Construct& n) -> Value {
        if (n.args.empty()) {
            return {atom(n.tag)};
        }
        auto parts = words(values(n.args));
        parts.insert(parts.begin(), atom(n.tag));
        return {object("kex_tagged", parts)};
    }
    auto simple(const ir::MakeTuple& n) -> Value {
        return {object("kex_tuple", words(values(n.elements)))};
    }
    auto simple(const ir::MakeList& n) -> Value {
        const auto elements = words(values(n.elements));
        auto list = n.rest ? word(value(*n.rest)) : atom("[]");
        for (auto at = elements.rbegin(); at != elements.rend(); ++at) {
            list = runtime("kex_cons", {*at, list});
        }
        return {list};
    }
    auto simple(const ir::FieldGet& n) -> Value {
        return part(word(value(n.record)), static_cast<std::size_t>(n.position - 1));
    }
    auto simple(const ir::Lambda& n) -> Value {
        return {closure(n)};
    }
    // Only a Float is kept otherwise where it is known to be one.
    auto simple(const ir::Convert& n) -> std::optional<Value> {
        return isBare(n.from) == isBare(n.to) ? simpleValue(*n.value)
                                              : kept(value(n.value), isBare(n.to));
    }
    template <
        OneOf<ir::Let, ir::Seq, ir::Match, ir::Return, ir::LetRec, ir::TryThrow, ir::TryCatch> Node>
    auto simple(const Node&) -> std::nullopt_t {
        return std::nullopt;
    }
    template <Unsupported Node>
    auto simple(const Node& n) -> std::nullopt_t {
        unsupported(described(n), kTarget);
    }

    auto simple(const ir::Intrinsic& n) -> std::optional<Value> {
        if (n.operands == ir::Operands::Float && !n.raw) {
            if (auto result = bareOperation(n)) {
                return result;
            }
        }
        const auto call = [&](const std::string& name) -> Value {
            return {runtime(name, words(values(n.args)))};
        };
        // With the place it is written at, which a failure names.
        const auto arithmetic = [&](const std::string& name) -> Value {
            m_declarations.insert("i64 @" + name + "(i64, i64, ptr, i64)");
            const auto args = words(values(n.args));
            const auto result = fresh();
            line(
                result + " = call i64 @" + name + "(i64 " + args[0] + ", i64 " + args[1] + ", " +
                site(n.overflowSite) + ")");
            return {result};
        };
        const auto tested = [&] { return word(value(n.args[0])); };
        switch (n.op) {
            case Op::And:
            case Op::Or:
            case Op::Both:
            case Op::Either: return std::nullopt;
            case Op::Add: return arithmetic("kex_add");
            case Op::Sub: return arithmetic("kex_sub");
            case Op::Mul: return arithmetic("kex_mul");
            case Op::Neg: return call("kex_neg");
            case Op::Quot: return arithmetic("kex_div");
            case Op::Mod: return call("kex_rem");
            case Op::SameNumber: return call("kex_same_number");
            case Op::Eq: return call("kex_equal");
            case Op::OtherNumber: return call("kex_other_number");
            case Op::Neq: return call("kex_unequal");
            case Op::Lt: return call("kex_less");
            case Op::Gt: return call("kex_greater");
            case Op::Lte: return call("kex_at_most");
            case Op::Gte: return call("kex_at_least");
            case Op::Not: return call("kex_not");
            case Op::Join:
                return Value{runtime("kex_join", {object("kex_tuple", words(values(n.args)))})};
            case Op::TupleSize: return call("kex_tuple_size");
            case Op::Div: return arithmetic("kex_div");
            case Op::Pow: return arithmetic("kex_pow");
            case Op::IsInteger: return call("kex_is_integer");
            case Op::IsFloat: return call("kex_is_float");
            case Op::IsNumber: return call("kex_is_number");
            case Op::IsString: return call("kex_is_string");
            case Op::IsBool: {
                const auto asked = tested();
                const auto either = fresh();
                const auto yes = same(asked, atom("true"));
                const auto no = same(asked, atom("false"));
                line(either + " = or i1 " + yes + ", " + no);
                return truth(either);
            }
            case Op::IsFunction: return call("kex_is_function");
            case Op::IsAtom: return call("kex_is_atom");
            case Op::IsList: return call("kex_is_list");
            case Op::IsMap: return call("kex_is_map");
            case Op::IsTuple: return call("kex_is_any_tuple");
            case Op::TakesArguments: return call("kex_takes_arguments");
            case Op::IsTagged: {
                const auto asked = tested();
                const auto shape = shapeOf(n, kTarget);
                return Value{runtime(
                    "kex_is_tagged", {asked, atom(shape.tag), std::to_string(shape.fields)})};
            }
            case Op::IsProcess: return call("kex_is_process");
            case Op::IsReference: return call("kex_is_reference");
        }
        return std::nullopt;
    }

    // ── Bare Floats ─────────────────────────────────────────────────────────

    // The bytes of `text` and how many, as arguments.
    auto site(const std::string& text) -> std::string {
        return text.empty() ? "ptr null, i64 0"
                            : "ptr " + bytes(text) + ", i64 " + std::to_string(text.size());
    }

    auto comparedBare(const std::string& how, const Value& a, const Value& b) -> std::string {
        const auto result = fresh();
        line(result + " = " + how + " double " + a.name + ", " + b.name);
        return result;
    }

    // An operation on two Floats, in the machine's own instructions; nothing
    // for one there is none of.
    auto bareOperation(const ir::Intrinsic& n) -> std::optional<Value> {
        const auto operands = [&] {
            auto args = values(n.args);
            for (auto& arg : args) {
                arg = bare(arg);
            }
            return args;
        };
        // The number is the runtime's `Operation`.
        const auto calculated = [&](const char* instruction, int operation) -> Value {
            const auto args = operands();
            const Value result{fresh(), true};
            line(
                result.name + " = " + instruction + " double " + args[0].name + ", " +
                args[1].name);
            requireFinite(result, operation, args, n.overflowSite);
            return result;
        };
        const auto compared = [&](const char* how) -> Value {
            const auto args = operands();
            return truth(comparedBare(how, args[0], args[1]));
        };
        // The same value too: `0.0` is not `-0.0`.
        const auto identical = [&](const char* how) -> Value {
            std::vector<std::string> bits;
            for (const auto& arg : operands()) {
                bits.push_back(fresh());
                line(bits.back() + " = bitcast " + arg.typed() + " to i64");
            }
            const auto result = fresh();
            line(result + " = icmp " + how + " i64 " + bits[0] + ", " + bits[1]);
            return truth(result);
        };
        switch (n.op) {
            case Op::Add: return calculated("fadd", 0);
            case Op::Sub: return calculated("fsub", 1);
            case Op::Mul: return calculated("fmul", 2);
            case Op::Div: return calculated("fdiv", 3);
            case Op::Neg: {
                const Value result{fresh(), true};
                line(result.name + " = fneg " + operands()[0].typed());
                return result;
            }
            case Op::Eq: return identical("eq");
            case Op::Neq: return identical("ne");
            case Op::SameNumber: return compared("fcmp oeq");
            case Op::OtherNumber: return compared("fcmp une");
            case Op::Lt: return compared("fcmp olt");
            case Op::Gt: return compared("fcmp ogt");
            case Op::Lte: return compared("fcmp ole");
            case Op::Gte: return compared("fcmp oge");
            default: return std::nullopt;
        }
    }

    // Ends the program where `result` is no Float of Kex's.
    auto requireFinite(
        const Value& result,
        int operation,
        const std::vector<Value>& args,
        const std::string& where) -> void {
        m_declarations.insert("double @llvm.fabs.f64(double)");
        m_declarations.insert(
            "void @kex_float_failed(i64, double, double, ptr, i64) cold noreturn");
        const auto size = fresh();
        line(size + " = call double @llvm.fabs.f64(" + result.typed() + ")");
        const auto finite = comparedBare("fcmp one", {size, true}, {"0x7FF0000000000000", true});
        const auto failed = label();
        const auto on = label();
        branch(finite, on, failed);
        open(failed);
        line(
            "call void @kex_float_failed(i64 " + std::to_string(operation) + ", " + given(args) +
            ", " + site(where) + ")");
        end("unreachable");
        open(on);
    }

    // The code of a function value, checked to take these arguments, and the
    // arguments with the value itself first: its code reads what it captured.
    auto indirect(const ir::CallIndirect& call) -> std::pair<std::string, std::string> {
        std::vector<Value> args;
        for (const auto& arg : words(values(call.args))) {
            args.push_back({arg});
        }
        const Value callee{word(value(call.callee))};
        m_declarations.insert("ptr @kex_code(i64, i64)");
        const auto code = fresh();
        line(
            code + " = call ptr @kex_code(" + callee.typed() + ", i64 " +
            std::to_string(args.size()) + ")");
        args.insert(args.begin(), callee);
        return {code, given(args)};
    }

    auto closure(const ir::Lambda& lambda) -> std::string {
        std::set<std::string> free;
        ir::collectFree(*lambda.body, {lambda.params.begin(), lambda.params.end()}, free);
        std::vector<Value> variables;
        for (const auto& name : free) {
            variables.push_back(value(ir::var(name)));
        }
        auto captured = words(variables);
        const auto name = "@block." + std::to_string(m_count++);
        std::vector<Value> params{{"%self"}};
        for (std::size_t i = 0; i < lambda.params.size(); i++) {
            params.push_back({"%p" + std::to_string(i)});
        }
        const Names<Value>::Scope scope(m_names);
        const bool outer = std::exchange(m_inLambda, true);
        define(name, params, false, [&] {
            for (std::size_t i = 0; i < lambda.params.size(); i++) {
                m_names.bind(lambda.params[i], params[i + 1]);
            }
            std::size_t at = 0;
            for (const auto& variable : free) {
                const auto found = part("%self", 2 + at);
                m_names.bind(variable, kept(found, variables[at].bare));
                at++;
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
        const Names<Value>::Scope scope(m_names);
        Value bound;
        {
            const Names<Value>::Scope inner(m_names);
            bound = value(n.value);
        }
        m_names.bind(n.name, bound);
        emit(n.body, join);
    }
    auto write(const ir::Convert& n, Join* join) -> void {
        if (isBare(n.from) == isBare(n.to)) {
            emit(n.value, join);
        } else {
            deliver(*simple(n), join);
        }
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
        emit(n.value, nullptr);
    }
    auto write(const ir::TryThrow& n, Join*) -> void {
        raise("kex_try_failed", value(n.error));
    }
    // C's `setjmp`: what fails in the body goes on right after it.
    auto write(const ir::TryCatch& n, Join* join) -> void {
        const auto handler = fresh();
        // As large as the runtime's `Handler` is anywhere.
        m_allocations += "  " + handler + " = alloca [512 x i8], align 16\n";
        m_declarations.insert("void @kex_try_begin(ptr, i64)");
        m_declarations.insert("i32 @_setjmp(ptr) returns_twice");
        line("call void @kex_try_begin(ptr " + handler + ", i64 " + (n.tryOnly ? "1" : "0") + ")");
        const auto again = fresh();
        line(again + " = call i32 @_setjmp(ptr " + handler + ") returns_twice");
        const auto first = fresh();
        line(first + " = icmp eq i32 " + again + ", 0");
        const auto body = label();
        const auto failed = label();
        branch(first, body, failed);
        open(body);
        {
            const Names<Value>::Scope scope(m_names);
            m_tries.push_back(handler);
            emit(n.body, join);
            m_tries.pop_back();
        }
        open(failed);
        choose({{runtime("kex_failure", {})}}, clausesOf(n), join, "kex_try_failed");
    }
    auto write(const ir::Intrinsic& n, Join* join) -> void {
        const auto both = connective(n.op);
        if (!both) {
            deliver(*simple(n), join);
            return;
        }
        const auto left = isTrue(word(value(n.args[0])));
        const auto right = label();
        const auto known = label();
        branch(left, *both ? right : known, *both ? known : right);
        open(right);
        emit(n.args[1], join);
        open(known);
        deliver({atom(*both ? "false" : "true")}, join);
    }
    auto write(const ir::Call& n, Join* join) -> void {
        if (auto* local = localOf(n)) {
            write(n, *local, join);
            return;
        }
        // A call in a `trying` is over before that is.
        if (join || !n.module.empty() || !m_tries.empty()) {
            deliver(*simple(n), join);
            return;
        }
        const auto name = called(n);
        tail(name, givenTo(name, values(n.args)), m_bareResults.at(name));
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

    auto write(const ir::LetRec& n, Join* join) -> void {
        Local local{&n, m_names, {}, {}, nullptr, 0, {}};
        m_locals.push_back(&local);
        if (entriesOf(n) <= 1) {
            emit(n.contBody, join);
        } else {
            // Its parameters are of any type.
            start(local, std::vector<Value>(n.params.size()), join);
            emit(n.contBody, join);
            repeat(local);
        }
        m_locals.pop_back();
    }

    auto write(const ir::Call& n, Local& local, Join* join) -> void {
        const auto args = values(n.args);
        const bool enters = local.start.empty();
        if (enters) {
            start(local, args, join);
        } else if (join != local.join) {
            unsupportedCall(kTarget);
        }
        std::vector<std::string> brought;
        for (std::size_t i = 0; i < args.size(); i++) {
            brought.push_back(kept(args[i], local.params[i].bare).name);
        }
        if (m_ended) {
            return;
        }
        leaveTries(local.tries);
        local.given.emplace_back(m_block, std::move(brought));
        go(local.start);
        if (enters) {
            repeat(local);
        }
    }

    // `local` can be entered, with values kept as `like` are.
    auto start(Local& local, const std::vector<Value>& like, Join* join) -> void {
        local.start = label();
        local.join = join;
        local.tries = m_tries.size();
        for (const auto& value : like) {
            local.params.push_back({fresh(), value.bare});
        }
    }

    // The body of `local`, after the blocks that enter it: the ones that go
    // through it again are known when it is written.
    auto repeat(Local& local) -> void {
        if (local.given.empty()) {
            return;
        }
        const auto outerNames = std::exchange(m_names, local.names);
        std::string before;
        std::swap(before, m_out);
        open(local.start);
        const auto label = std::exchange(m_out, {});
        for (std::size_t i = 0; i < local.params.size(); i++) {
            m_names.bind(local.node->params[i], local.params[i]);
        }
        emit(local.node->funBody, local.join);
        m_names = outerNames;
        std::swap(before, m_out);
        m_out += label;
        const bool isEnded = std::exchange(m_ended, false);
        for (std::size_t i = 0; i < local.params.size(); i++) {
            std::string ways;
            for (const auto& [from, brought] : local.given) {
                ways += (ways.empty() ? "[ " : ", [ ") + brought[i] + ", %" + from + " ]";
            }
            line(local.params[i].name + " = phi " + local.params[i].type() + " " + ways);
        }
        m_out += before;
        m_ended = isEnded;
    }

    auto write(const ir::CallIndirect& n, Join* join) -> void {
        if (join || !m_tries.empty()) {
            deliver(simple(n), join);
            return;
        }
        const auto [code, args] = indirect(n);
        tail(code, args, false);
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

    auto tail(const std::string& code, const std::string& args, bool bareResult) -> void {
        const Value result{fresh(), bareResult};
        line(
            result.name + " = musttail call tailcc " + result.type() + " " + code + "(" + args +
            ")");
        end("ret " + result.typed());
    }

    Names<Value> m_names;
    std::string m_globals;
    std::set<std::string> m_declarations;
    std::string m_functions;
    // By what makes each, and of what.
    std::map<std::pair<std::string, std::string>, std::string> m_constants;
    std::map<std::string, std::string> m_own;
    // Which parameters and results of the program's functions are bare Floats.
    std::map<std::string, std::vector<bool>> m_bareParams;
    std::map<std::string, bool> m_bareResults;
    std::vector<Local*> m_locals;
    // The handlers of the `trying` bodies it is in, the outermost first, and the
    // room for all handlers of the function.
    std::vector<std::string> m_tries;
    std::string m_allocations;
    // The function being written, the block in it, and whether that has ended.
    std::string m_out;
    std::string m_block;
    bool m_ended = false;
    // The blocks something goes to.
    std::set<std::string> m_entered;
    bool m_bareResult = false;
    bool m_inLambda = false;
    std::size_t m_count = 0;
    // Beside `gmp`, for pkg-config.
    std::string m_libraries;
};

class Native : public Backend {
public:
    auto name() const -> std::string override {
        return kTarget;
    }
    auto constructor() const -> std::string override {
        return names::kNativeBackend;
    }
    auto intrinsics() const -> const std::set<std::string>& override {
        static const auto defined = intrinsicsIn(kNativeRuntime);
        return defined;
    }
    auto emit(const WholeProgram& program, const std::string& stem) const -> Files override {
        return {
            {stem + ".ll", Emitter(program).text()},
            {kFile, (usesPcre2(program) ? kUsesPcre2 : "") + std::string(kNativeRuntime)}};
    }
};

} // namespace

auto nativeBackend() -> const Backend& {
    static const Native backend;
    return backend;
}

} // namespace kex::backend
