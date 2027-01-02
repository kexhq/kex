#include "test.hxx"
#include "../src/backend/conversions.hxx"
#include "../src/compiled/expand.hxx"
#include "../src/compiled/reify.hxx"
#include "../src/common/prelude_interfaces.hxx"
#include "../src/ir/emit_core.hxx"
#include "../src/ir/passes/clause_tests.hxx"
#include "../src/ir/passes/upgrade.hxx"
#include "../src/ir/passes/guards.hxx"
#include "../src/ir/passes/simplify.hxx"
#include "../src/ir/passes/bool_conditions.hxx"
#include "../src/ir/passes/specialize.hxx"
#include "../src/ir/erlang_import.hxx"
#include "../src/ir/erlang_operations.hxx"
#include "../src/ir/primitives.hxx"
#include "../src/ir/verify.hxx"
#include "../src/ir/walk.hxx"
#include "../src/ir/serialize.hxx"
#include "../src/beam/beam_file.hxx"
#include "../src/hir/hir.hxx"
#include "../src/ir/lower.hxx"
#include "../src/lexer/lexer.hxx"
#include "../src/parser/parser.hxx"
#include "../src/semantic/analyzer.hxx"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>

using namespace test;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// Minimal external modules covering the most commonly used namespace modules.
auto stdlibExternal() -> kex::ir::ExternalModules {
    kex::ir::ExternalModules ext;
    auto addExport = [&](const char* mod, const char* beamMod, const char* fn, const char* beamFn,
                         int arity) {
        ext.nameToAtom[mod] = beamMod;
        std::string key = std::string(mod) + "." + fn;
        ext.exportToBeamFn[key] = beamFn;
        ext.exportArity[key] = arity;
    };
    addExport("IO", "Kex.IO", "printLine", "printLine", 1);
    addExport("IO", "Kex.IO", "print", "print", 1);
    addExport("IO", "Kex.IO", "putLine", "putLine", 1);
    addExport("IO", "Kex.IO", "put", "put", 1);
    addExport("IO", "Kex.IO", "inspect", "inspect", 1);
    addExport("IO", "Kex.IO", "readLine", "readLine", 0);
    addExport("IO", "Kex.IO", "readChar", "readChar", 0);
    addExport("IO", "Kex.IO", "printError", "printError", 1);
    addExport("IO", "Kex.IO", "warn", "warn", 1);
    addExport("IO", "Kex.IO", "warning", "warning", 1);
    addExport("Process", "Kex.Process", "self", "self", 0);
    addExport("Process", "Kex.Process", "exit", "exit", 2);
    addExport("Process", "Kex.Process", "register", "register", 2);
    addExport("Process", "Kex.Process", "whereIs", "whereIs", 1);
    addExport("System", "Kex.System", "exit", "exit", 1);
    addExport("Math", "Kex.Math", "PI", "PI", 0);
    addExport("Task", "Kex.Task", "start", "start", 1);
    addExport("Task", "Kex.Task", "awaitAll", "awaitAll", 1);
    addExport("Mock.FS", "Kex.Mock.FS", "File", "File", 2);
    addExport("Mock.FS", "Kex.Mock.FS", "Directory", "Directory", 1);
    addExport("Mock.FS", "Kex.Mock.FS", "clear", "clear", 0);
    ext.receiverFunctions["to"].push_back({"kex_prelude", "to", 2});
    ext.receiverFunctions["or"].push_back({"kex_prelude", "or", 2});
    return ext;
}

auto countOccurrences(const std::string& haystack, const std::string& needle) -> std::size_t {
    std::size_t count = 0;
    for (std::size_t at = haystack.find(needle); at != std::string::npos;
         at = haystack.find(needle, at + needle.size())) {
        count++;
    }
    return count;
}

// The prelude's interfaces, as the compiler checks a program against them.
auto testInterfaces() -> const kex::semantic::ImportedInterfaces& {
#ifdef KEX_RUNTIME_BEAM_DIR
    return kex::preludeSemanticInterfaces(KEX_RUNTIME_BEAM_DIR);
#else
    return kex::preludeSemanticInterfaces("");
#endif
}

// A program lowered as the compiler lowers it: checked first, so lowering
// reads the checker's decisions (a fixture the check rejects keeps what was
// decided), against the prelude's externals with the fixture's own laid
// over them. `lower` is lowerProgram or lowerModules.
// `interfaces` is what the checker sees, the prelude's by default.
template <typename Lower>
auto lowerCheckedWith(
    const kex::ast::Program& program,
    const std::string& stem,
    kex::ir::LowerContext context,
    Lower lower,
    const kex::semantic::ImportedInterfaces* interfaces = nullptr) {
    kex::semantic::Analyzer analyzer(interfaces ? interfaces : &testInterfaces());
    (void)analyzer.analyze(program);
    const kex::hir::Program hir(program, analyzer);
    context.hir = &hir;
    kex::ir::ExternalModules externals;
#ifdef KEX_RUNTIME_BEAM_DIR
    externals = kex::preludeRegistry(KEX_RUNTIME_BEAM_DIR).buildExternalModules();
#endif
    if (context.externals) {
        externals = kex::ir::mergeExternalModules(externals, *context.externals);
    }
    context.externals = &externals;
    return lower(program, stem, context);
}

auto lowerChecked(
    const kex::ast::Program& program, const std::string& stem, kex::ir::LowerContext context = {})
    -> kex::ir::Module {
    return lowerCheckedWith(program, stem, context, &kex::ir::lowerProgram);
}

auto lowerModulesChecked(
    const kex::ast::Program& program,
    const std::string& stem,
    kex::ir::LowerContext context = {},
    const kex::semantic::ImportedInterfaces* interfaces = nullptr) -> std::vector<kex::ir::Module> {
    return lowerCheckedWith(program, stem, context, &kex::ir::lowerModules, interfaces);
}

// A lowered module as the emitter receives it: `when` guards expanded (the
// `guards` pass), without the hot-reload points most expectations leave out.
auto emitted(kex::ir::Module module) -> kex::ir::EmitResult {
    kex::ir::expandGuards(module);
    return kex::ir::emitCore(module);
}

// The checked production path with the `simplify` pass run first, as the
// module pipeline runs it.
auto emitSimplified(const std::string& source, const std::string& stem) -> std::string {
    kex::Lexer lexer(source);
    auto tokens = lexer.tokenizeAll();
    kex::Parser parser(std::move(tokens));
    auto program = parser.parseProgram();
    auto ext = stdlibExternal();
    auto module = lowerChecked(program, stem, {.externals = &ext});
    kex::ir::simplifyModule(module);
    return emitted(std::move(module)).source;
}

// The operations in the body of `name` as lowering writes them, in the order
// they stand.
auto operationsOf(const std::string& source, const std::string& name, const std::string& stem)
    -> std::vector<kex::ir::Intrinsic> {
    kex::Lexer lexer(source);
    auto tokens = lexer.tokenizeAll();
    kex::Parser parser(std::move(tokens));
    auto program = parser.parseProgram();
    const auto module = lowerChecked(program, stem);
    std::vector<kex::ir::Intrinsic> found;
    const std::function<void(const kex::ir::Expr&)> visit = [&](const kex::ir::Expr& e) {
        if (const auto* in = std::get_if<kex::ir::Intrinsic>(&e.node)) {
            found.push_back({in->op, {}, in->overflowSite, in->operands, in->raw, in->faultSite});
        }
        kex::ir::forEachChild(e, [&](const kex::ir::ExprPtr& c) {
            if (c) {
                visit(*c);
            }
        });
    };
    for (const auto& fn : module.functions) {
        if (fn.name == name) {
            visit(*fn.clauses.at(0).body);
        }
    }
    return found;
}

auto lowerSource(const std::string& source, kex::ir::LowerContext context = {}) -> kex::ir::Module {
    kex::Lexer lexer(source);
    auto tokens = lexer.tokenizeAll();
    kex::Parser parser(std::move(tokens));
    const auto program = parser.parseProgram();
    return lowerChecked(program, "types", context);
}

auto shown(const kex::ir::Type& type) -> std::string {
    static const std::vector<std::string> kinds{"Any",    "Integer", "Float",   "Bool",
                                                "String", "Char",    "Atom",    "List",
                                                "Map",    "record ", "variant "};
    return kinds.at(static_cast<std::size_t>(type.kind)) + type.name.text();
}

auto functionOf(const std::vector<kex::ir::FunDef>& functions, const std::string& name)
    -> const kex::ir::FunDef& {
    for (const auto& function : functions) {
        if (function.name == name) {
            return function;
        }
    }
    throw std::runtime_error("no function " + name);
}

// What each clause of `function` takes and returns, a line each.
auto typesOf(const kex::ir::FunDef& function) -> std::string {
    std::string out;
    for (const auto& clause : function.clauses) {
        std::string params;
        for (const auto& param : clause.params) {
            params += (params.empty() ? "" : ", ") + shown(param->proven.type);
        }
        out += (out.empty() ? "" : "\n") + params + " -> " + shown(clause.result);
    }
    return out;
}

// The conversions in `e`, in the order they stand.
auto conversionsIn(const kex::ir::Expr& e) -> std::string {
    std::string out;
    if (const auto* convert = std::get_if<kex::ir::Convert>(&e.node)) {
        out = "[" + shown(convert->from) + " > " + shown(convert->to) + "]";
    }
    kex::ir::forEachChild(e, [&](const kex::ir::ExprPtr& c) {
        if (c) {
            out += conversionsIn(*c);
        }
    });
    return out;
}

// Lowered, blocks specialized, then (with `boolConditions`) the
// bool-conditions pass: what a condition's truthiness test becomes.
auto emitSpecialized(const std::string& source, const std::string& stem, bool boolConditions)
    -> std::string {
    kex::Lexer lexer(source);
    auto tokens = lexer.tokenizeAll();
    kex::Parser parser(std::move(tokens));
    auto program = parser.parseProgram();
    auto ext = stdlibExternal();
    auto module = lowerChecked(program, stem, {.externals = &ext});
    kex::ir::specializeBlocks(module);
    if (boolConditions) {
        kex::ir::boolConditions(module);
    }
    return emitted(std::move(module)).source;
}

auto occurrences(const std::string& text, const std::string& part) -> std::size_t {
    std::size_t count = 0;
    for (auto at = text.find(part); at != std::string::npos; at = text.find(part, at + 1)) {
        ++count;
    }
    return count;
}

// The body emitted for `name`/`arity`, up to the next definition.
auto bodyOf(const std::string& core, const std::string& name, int arity = 0) -> std::string {
    const auto head = "'" + name + "'/" + std::to_string(arity) + " =";
    const auto start = core.find(head);
    if (start == std::string::npos) {
        return {};
    }
    const auto end = core.find("\n\n", start);
    return core.substr(start, end == std::string::npos ? std::string::npos : end - start);
}

// Parse Kex source and emit Core Erlang text through the production IR path.
auto emit(const std::string& source, const std::string& stem = "test") -> std::string {
    kex::Lexer lexer(source);
    auto tokens = lexer.tokenizeAll();
    kex::Parser parser(std::move(tokens));
    auto program = parser.parseProgram();
    auto ext = stdlibExternal();
    return emitted(lowerChecked(program, stem, {.externals = &ext})).source;
}

// The production path with hot-reload upgrade points inserted, as main.cxx
// runs it before every emit.
auto emitUpgradable(const std::string& source, const std::string& stem = "test") -> std::string {
    kex::Lexer lexer(source);
    auto tokens = lexer.tokenizeAll();
    kex::Parser parser(std::move(tokens));
    auto program = parser.parseProgram();
    auto ext = stdlibExternal();
    auto module = lowerChecked(program, stem, {.externals = &ext});
    kex::ir::expandGuards(module);
    kex::ir::insertUpgradePoints(module);
    return kex::ir::emitCore(module).source;
}

// Exercise the current AST -> IR -> Core Erlang pipeline used by `kex --run`.
auto emitIr(const std::string& source, const std::string& stem = "test") -> std::string {
    kex::Lexer lexer(source);
    auto tokens = lexer.tokenizeAll();
    kex::Parser parser(std::move(tokens));
    auto program = parser.parseProgram();
    auto ext = stdlibExternal();
    return emitted(lowerChecked(program, stem, {.externals = &ext})).source;
}

auto emitWithExternal(
    const std::string& source,
    const kex::ir::ExternalModules& external,
    const std::string& stem = "external") -> std::string {
    kex::Lexer lexer(source);
    kex::Parser parser(lexer.tokenizeAll());
    auto program = parser.parseProgram();
    return emitted(lowerChecked(program, stem, {.externals = &external})).source;
}

auto emitWithResolvedCalls(
    const std::string& source,
    const kex::semantic::ImportedInterfaces& interfaces,
    const std::string& stem = "resolved_calls") -> std::string {
    kex::Lexer lexer(source);
    kex::Parser parser(lexer.tokenizeAll());
    auto program = parser.parseProgram();
    kex::semantic::Analyzer analyzer(&interfaces);
    assertTrue(analyzer.analyze(program), "fixture should pass semantic analysis");
    const kex::hir::Program hir(program, analyzer);
    return emitted(kex::ir::lowerProgram(program, stem, {.hir = &hir})).source;
}

#ifdef KEX_RUNTIME_BEAM_DIR
// End-to-end fixtures use the same checked interfaces and hidden protocol
// dictionaries as the compiler. The smaller emit() helper intentionally
// remains analyzer-free for isolated lowering tests.
auto emitProduction(const std::string& source, const std::string& stem) -> std::string {
    kex::Lexer lexer(source);
    kex::Parser parser(lexer.tokenizeAll());
    auto program = parser.parseProgram();
    const auto& interfaces = kex::preludeSemanticInterfaces(KEX_RUNTIME_BEAM_DIR);
    kex::semantic::Analyzer analyzer(&interfaces);
    assertTrue(analyzer.analyze(program), "fixture should pass semantic analysis");
    auto external = kex::preludeRegistry(KEX_RUNTIME_BEAM_DIR).buildExternalModules();
    const kex::hir::Program hir(program, analyzer);
    return emitted(kex::ir::lowerProgram(program, stem, {.externals = &external, .hir = &hir}))
        .source;
}
#endif

auto emitWithPrelude(
    const std::string& source,
    const std::unordered_set<std::string>& receiverFunctions,
    const std::string& stem = "prelude_receiver") -> std::string {
    kex::Lexer lexer(source);
    kex::Parser parser(lexer.tokenizeAll());
    auto program = parser.parseProgram();
    kex::ir::ExternalModules ext;
    for (const auto& name : receiverFunctions) {
        for (int arity = 1; arity <= 4; arity++) {
            ext.receiverFunctions[name].push_back({"kex_prelude", name, arity});
        }
    }
    return emitted(lowerChecked(program, stem, {.externals = &ext})).source;
}

auto emitWithExternalRecords(
    const std::string& source,
    const std::vector<kex::ir::ExternalRecordLayout>& records,
    const std::string& stem = "external_records") -> std::string {
    kex::Lexer lexer(source);
    kex::Parser parser(lexer.tokenizeAll());
    auto program = parser.parseProgram();
    // The checker sees the same records, as it does when an interface
    // supplies them: which record a name means is its answer.
    auto interfaces = testInterfaces();
    for (const auto& record : records) {
        interfaces.recordArities[record.name] = record.fields.size();
        auto& fields = interfaces.recordFields[record.name];
        for (const auto& field : record.fields) {
            interfaces.recordFieldNames[record.name].insert(field);
            fields[field] = kex::semantic::Type::unknown();
        }
    }
    return emitted(lowerCheckedWith(
                       program, stem, {.externalRecords = &records}, &kex::ir::lowerProgram,
                       &interfaces))
        .source;
}

// Compile an IR-pipeline Core Erlang module and return main/0's value. The
// sources below deliberately avoid prelude calls, so this unit path stays
// independent of main.cxx's prelude-loading bootstrap.
auto runIrOnBeam(const std::string& source, const std::string& stem) -> std::string {
    auto corePath = "/tmp/kex_" + stem + ".core";
    std::ofstream core(corePath);
    core << emitIr(source, stem);
    core.close();

    auto compile = "erlc +from_core -pa runtime/beam -o /tmp " + corePath + " 2>&1";
    auto compileResult = std::system(compile.c_str());
    if (compileResult != 0) {
        std::ifstream dbg(corePath);
        std::string coreContent(
            (std::istreambuf_iterator<char>(dbg)), std::istreambuf_iterator<char>());
        std::cerr << "=== Generated Core Erlang (" << corePath << ") ===\n"
                  << coreContent << "\n=== END ===\n";
    }
    assertEqual(compileResult, 0, "erlc should compile IR output");

    auto run = "erl -noshell -pa build/runtime/beam -pa runtime/beam -pa /tmp -eval "
               "'io:format(\"~p~n\", [kex_" +
               stem + ":main()]), halt()'";
    // A lambda, not `decltype(&pclose)`: pclose's attributes are dropped
    // from a template argument, which GCC warns about.
    const auto closePipe = [](FILE* file) { pclose(file); };
    std::unique_ptr<FILE, decltype(closePipe)> pipe(popen(run.c_str(), "r"), closePipe);
    assertTrue(pipe != nullptr, "popen should run the BEAM module");
    std::string output;
    char buf[256];
    while (fgets(buf, sizeof(buf), pipe.get())) {
        output += buf;
    }
    while (!output.empty() && (output.back() == '\n' || output.back() == '\r')) {
        output.pop_back();
    }
    return output;
}

// Returns true if `haystack` contains `needle` as a substring.
auto contains(const std::string& haystack, const std::string& needle) -> bool {
    return haystack.find(needle) != std::string::npos;
}

// Whether `out` makes the remote call `needle` names: `call 'M':'f'`,
// optionally followed by `(` or by its whole argument list, or ending inside
// the function's name to match any function it begins. A call that can fault
// is not written that way but through its target's located helper,
// `'__kexLocatedN'/K = fun (_A0, ..., _Site) -> try call 'M':'f'(_A0, ...)`,
// applied as `apply '__kexLocatedN'/K(Args..., "site")`, so that form counts
// too.
auto callsRemote(const std::string& out, const std::string& needle) -> bool {
    if (contains(out, needle)) {
        return true;
    }
    const auto open = needle.find('(');
    if (open == std::string::npos || needle.back() != ')') {
        return false;
    }
    const auto target = needle.substr(0, open + 1);
    const auto inner = needle.substr(open + 1, needle.size() - open - 2);
    const std::string helperStart = "'__kexLocated";
    for (auto at = out.find(helperStart); at != std::string::npos;
         at = out.find(helperStart, at + 1)) {
        // A definition: `'__kexLocatedN'/K =`, its body up to the next one.
        auto nameEnd = out.find('/', at);
        if (nameEnd == std::string::npos) {
            break;
        }
        while (++nameEnd < out.size() && std::isdigit(static_cast<unsigned char>(out[nameEnd]))) {}
        if (out.compare(nameEnd, 2, " =") != 0) {
            continue;
        }
        const auto name = out.substr(at, nameEnd - at);
        const auto body = out.substr(nameEnd, out.find("\n'", nameEnd) - nameEnd);
        if (!contains(body, target)) {
            continue;
        }
        if (contains(out, "apply " + name + "(" + (inner.empty() ? "" : inner + ", "))) {
            return true;
        }
    }
    return false;
}

// A call of the prelude's `name`: its dispatcher, or the per-type
// implementation (`'map/List'`) a checked call goes to.
auto callsPrelude(const std::string& out, const std::string& name) -> bool {
    const auto call = "call 'kex_prelude':'" + name;
    return callsRemote(out, call + "'") || callsRemote(out, call + "/");
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

#ifdef KEX_RUNTIME_BEAM_DIR
// `source` checked against the built prelude, lowered, simplified with the
// prelude's inlinable functions (its KxIn chunk) and emitted.
// With `specialize`, blocks are written into copies first, as a build does.
auto simplifiedWithPrelude(
    const std::string& source, const std::string& stem, bool specialize = false) -> std::string {
    const auto beam =
        kex::beam::readBeamFile(std::string(KEX_RUNTIME_BEAM_DIR) + "/kex_prelude.beam");
    const auto* chunk = beam.findChunk("KxIn");
    assertTrue(chunk != nullptr, "kex_prelude.beam records its inlinable functions");
    kex::ir::setInlinableFunctions(
        [data = chunk->data](const std::string& module) -> std::optional<kex::ir::FunctionTable> {
            if (module == "kex_prelude") {
                return kex::ir::FunctionTable(data);
            }
            auto imported = kex::ir::importRuntimeFunctions(KEX_RUNTIME_BEAM_DIR, module);
            assertFalse(imported.empty(), module);
            if (imported.empty()) {
                return std::nullopt;
            }
            return kex::ir::FunctionTable(std::move(imported));
        });
    kex::Lexer lexer(source);
    kex::Parser parser(lexer.tokenizeAll());
    auto program = parser.parseProgram();
    const auto& interfaces = kex::preludeSemanticInterfaces(KEX_RUNTIME_BEAM_DIR);
    kex::semantic::Analyzer analyzer(&interfaces);
    assertTrue(analyzer.analyze(program), "fixture should pass semantic analysis");
    auto external = kex::preludeRegistry(KEX_RUNTIME_BEAM_DIR).buildExternalModules();
    const kex::hir::Program hir(program, analyzer);
    auto module = kex::ir::lowerProgram(program, stem, {.externals = &external, .hir = &hir});
    if (specialize) {
        kex::ir::specializeBlocks(module);
    }
    kex::ir::simplifyModule(module);
    kex::ir::setInlinableFunctions({});
    return emitted(std::move(module)).source;
}
#endif

int main() {
    describe("IR Core Erlang emitter — dispatcher routes", []() {
        // The per-type implementations a value of that type reaches through
        // its dispatcher: what devirtualization reads (KexiReceiverFunction::
        // implementation), recorded as the dispatcher lays its arms out.
        const auto routesOf = [](const std::string& source) {
            kex::Lexer lexer(source);
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            auto ext = stdlibExternal();
            return emitted(lowerChecked(program, "test", {.externals = &ext}))
                .routedImplementations;
        };
        it("routes owners whose guards cannot take each other's values", [&]() {
            const auto routes = routesOf(
                "record Box do\n  n : Integer\nend\n"
                "record Bag do\n  n : Integer\nend\n"
                "make Box do\n  let size -> Integer = @n\nend\n"
                "make Bag do\n  let size -> Integer = @n + 1\nend\n"
                "main do\n  IO.printLine(Box { n: 1 }.size)\nend\n");
            assertTrue(routes.count({"size/Box", 1}) > 0);
            assertTrue(routes.count({"size/Bag", 1}) > 0);
        });
        it("does not route a type an earlier, wider guard takes", [&]() {
            const auto routes = routesOf(
                "make Integer do\n  let kind -> String = \"int\"\nend\n"
                "make Number do\n  let kind -> String = \"num\"\nend\n"
                "main do\n  IO.printLine(1.kind)\nend\n");
            // Number sinks below Integer, so an Integer reaches its own;
            // a Number may be an Integer and is caught first.
            assertTrue(routes.count({"kind/Integer", 1}) > 0);
            assertTrue(routes.count({"kind/Number", 1}) == 0);
        });
        it("does not route a shadowed owner", [&]() {
            const auto routes = routesOf(
                "make Task do\n  let ping -> String = \"task\"\nend\n"
                "make Process<X> do\n  let ping -> String = \"pid\"\nend\n"
                "main do\n  IO.printLine(\"x\")\nend\n");
            // Both are pids at run time; the dispatcher keeps Task's arm.
            assertTrue(routes.count({"ping/Process", 1}) == 0);
        });
    });

    describe("IR Core Erlang emitter — module structure", []() {
        it("emits module header with correct name", []() {
            auto out = emit("main do\n  42\nend\n", "hello");
            assertTrue(contains(out, "module 'kex_hello'"), out);
        });

        it("exports main/0 for a no-arg main block", []() {
            auto out = emit("main do\n  42\nend\n");
            assertTrue(contains(out, "'main'/0"), out);
        });

        it("exports main/1 for a main(args) block", []() {
            auto out = emit("main(args) do\n  42\nend\n");
            assertTrue(contains(out, "'main'/1"), out);
        });

        it("closes the module with 'end'", []() {
            auto out = emit("main do\n  42\nend\n");
            // Last non-whitespace content should be "end"
            auto trimmed = out;
            while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.back()))) {
                trimmed.pop_back();
            }
            assertEqual(trimmed.substr(trimmed.size() - 3), std::string("end"));
        });

        it("exports top-level functions", []() {
            auto out = emit("let greet(name: String) = name\nmain do\n  greet(\"x\")\nend\n");
            assertTrue(contains(out, "'greet'/1"), out);
        });
    });

    describe("IR Core Erlang emitter — literals", []() {
        it("emits integer literal", []() {
            auto out = emit("main do\n  42\nend\n");
            assertTrue(contains(out, "42"), out);
        });

        it("emits float literal", []() {
            auto out = emit("main do\n  3.14\nend\n");
            assertTrue(contains(out, "3.14"), out);
        });

        it("emits string literals as UTF-8 binaries", []() {
            auto out = emit("main do\n  \"hello\"\nend\n");
            assertTrue(contains(out, "#<104>"), out);
        });

        it("emits true as atom 'true'", []() {
            auto out = emit("main do\n  true\nend\n");
            assertTrue(contains(out, "'true'"), out);
        });

        it("emits false as atom 'false'", []() {
            auto out = emit("main do\n  false\nend\n");
            assertTrue(contains(out, "'false'"), out);
        });

        it("emits None as the canonical variant atom", []() {
            auto out = emit("main do\n  None\nend\n");
            assertTrue(contains(out, "'None'"), out);
        });

        it("emits atom literal", []() {
            auto out = emit("main do\n  :ok\nend\n");
            assertTrue(contains(out, "ok"), out);
        });

        it("zero-arg variant tag emits as bare atom", []() {
            // Less (zero-arg variant) → 'Less' in Core Erlang
            auto out = emit("main do\n  Less\nend\n");
            assertTrue(contains(out, "'Less'"), out);
        });

        it("constructor pattern with args emits as tagged tuple", []() {
            // @Ok(x) in match → {'Ok', X} in Core Erlang
            auto out = emit(
                "let f(v) = match v do\n"
                "  @Ok(x) => x\n"
                "  @Error(e) => e\n"
                "end\n"
                "main do f(42) end\n");
            assertTrue(contains(out, "{'Ok'"), out);
            assertTrue(contains(out, "{'Error'"), out);
        });

        it("zero-arg constructor pattern emits as bare atom", []() {
            // @Less in match → 'Less' in Core Erlang
            auto out = emit(
                "let f(v) = match v do\n"
                "  @Less => -1\n"
                "  @Equal => 0\n"
                "  @Greater => 1\n"
                "end\n"
                "main do f(Less) end\n");
            assertTrue(contains(out, "'Less'"), out);
            assertTrue(contains(out, "'Equal'"), out);
            assertTrue(contains(out, "'Greater'"), out);
        });
    });

    describe("IR Core Erlang emitter — binary operators", []() {
        it("emits addition via kex_intrinsic_number:add (polymorphic + for numbers and strings)",
           []() {
               auto out = emit("main do\n  \"a\" + \"b\"\nend\n");
               // + dispatches through kex_intrinsic_number:add/2 which handles both number
               // addition (erlang:'+') and string concatenation (erlang:'++')
               // at runtime based on the operand types.
               assertTrue(callsRemote(out, "call 'kex_intrinsic_number':'add'"), out);
           });

        it("emits integer addition via erlang:'+'", []() {
            auto out = emit("main do\n  1 + 2\nend\n");
            assertTrue(callsRemote(out, "call 'erlang':'+'"), out);
        });

        it("emits subtraction via erlang:'-'", []() {
            auto out = emit("main do\n  5 - 3\nend\n");
            assertTrue(callsRemote(out, "call 'erlang':'-'"), out);
        });

        it("emits multiplication via erlang:'*'", []() {
            auto out = emit("main do\n  2 * 3\nend\n");
            assertTrue(callsRemote(out, "call 'erlang':'*'"), out);
        });

        it("emits integer division by a nonzero literal as div", []() {
            auto out = emit("main do\n  4 / 2\nend\n");
            assertTrue(callsRemote(out, "call 'erlang':'div'(4, 2)"), out);
            assertFalse(callsRemote(out, "'divide'"), out);
        });

        it("divides inline only a small dividend by a nonzero divisor", []() {
            auto out = emit(
                "let ratio(a: Integer, b: Integer) -> Integer = a / b\n"
                "main do\n  ratio(4, 2)\nend\n");
            assertTrue(callsRemote(out, "case <A, B> of"), out);
            assertTrue(callsRemote(out, "call 'erlang':'=<'(-576460752303423488, _Wc"), out);
            assertTrue(callsRemote(out, ", 576460752303423487)"), out);
            assertTrue(callsRemote(out, "call 'erlang':'div'(_Wc"), out);
            // A zero divisor or a big dividend takes the runtime division.
            assertTrue(callsRemote(out, "call 'kex_intrinsic_number':'divide'(_Wc"), out);
        });

        it("divides a Float by an Integer with the BIF", []() {
            auto out = emit(
                "let share(total: Float, parts: Integer) -> Float = total / parts\n"
                "main do\n  share(1.0, 2)\nend\n");
            assertTrue(callsRemote(out, "call 'erlang':'/'(Total, Parts)"), out);
            assertFalse(callsRemote(out, "'divide'(Total"), out);
        });

        it("catches a run of Float ops in one try and checks it again", []() {
            auto out = emit(
                "let norm(x: Float, y: Float, z: Float) -> Float = x * x + y * y + z * z\n"
                "main do\n  norm(1.0, 2.0, 3.0)\nend\n");
            size_t catches = 0;
            for (auto at = out.find("'badarith'"); at != std::string::npos;
                 at = out.find("'badarith'", at + 1)) {
                catches++;
            }
            assertTrue(catches == 1, out);
            // The values the run reads are tested once, then every op is the
            // bare BIF, computed in float registers from end to end; values
            // no test answers, and the handler, check each op again.
            assertTrue(contains(out, "case <X, Y, Z> of\n  <X, Y, Z> when"), out);
            assertTrue(occurrences(out, "call 'erlang':'is_float'(") == 3, out);
            assertTrue(callsRemote(out, "call 'erlang':'*'(X, X)"), out);
            assertTrue(!contains(out, "_Fl"), out);
            assertTrue(callsRemote(out, "call 'kex_intrinsic_number':'mul'(X, X, "), out);
            assertTrue(callsRemote(out, "call 'kex_intrinsic_number':'add'(_ir_T"), out);
        });

        it("reads a record's fields into a run of Float ops", []() {
            // `a.x - b.x` reads two fields: the run goes on past the reads,
            // so one test covers both values and one try the whole run.
            const auto out = simplifiedWithPrelude(
                "record Point do\n  x : Float\n  y : Float\nend\n"
                "let gap(a: Point, b: Point) -> Float do\n"
                "  let dx = a.x - b.x\n"
                "  let dy = a.y - b.y\n"
                "  dx * dx + dy * dy\n"
                "end\n",
                "float_run_fields");
            const auto body = bodyOf(out, "gap", 2);
            assertTrue(occurrences(body, "'badarith'") == 1, body);
            assertTrue(occurrences(body, "call 'erlang':'is_float'(") == 4, body);
            assertTrue(!contains(body, "_Fl"), body);
        });

        it("emits polymorphic equality through the number intrinsic", []() {
            auto out = emit("main do\n  1 == 1.0\nend\n");
            assertTrue(callsRemote(out, "call 'kex_intrinsic_number':'eq'"), out);
        });

        it("emits integer equality as the raw BIF", []() {
            auto out = emit("main do\n  1 == 1\nend\n");
            assertTrue(callsRemote(out, "call 'erlang':'=:='"), out);
        });

        it("emits less-than via erlang:'<'", []() {
            auto out = emit("main do\n  1 < 2\nend\n");
            assertTrue(callsRemote(out, "call 'erlang':'<'"), out);
        });

        it("emits greater-than via erlang:'>'", []() {
            auto out = emit("main do\n  2 > 1\nend\n");
            assertTrue(callsRemote(out, "call 'erlang':'>'"), out);
        });

        it("emits less-eq via erlang:'=<'", []() {
            auto out = emit("main do\n  1 <= 2\nend\n");
            assertTrue(callsRemote(out, "call 'erlang':'=<'"), out);
        });
    });

    describe("IR Core Erlang emitter — stdlib dispatch", []() {
        it("IO.printLine dispatches through companion module", []() {
            auto out = emit("main do\n  IO.printLine(\"hi\")\nend\n");
            assertTrue(callsRemote(out, "call 'Kex.IO':'printLine'"), out);
        });

        it("IO.print dispatches through companion module", []() {
            auto out = emit("main do\n  IO.print(\"hi\")\nend\n");
            assertTrue(callsRemote(out, "call 'Kex.IO':'print'"), out);
        });

        it("IO.printError dispatches through companion module", []() {
            auto out = emit("main do\n  IO.printError(\"bad\")\nend\n");
            assertTrue(callsRemote(out, "call 'Kex.IO':'printError'"), out);
        });

        it("Mock.FS dispatches through its companion module", []() {
            auto out = emit(
                "main do\n"
                "  Mock.FS.File(\"a.txt\", \"hello\")\n"
                "  Mock.FS.Directory(\"cache\")\n"
                "  Mock.FS.clear()\n"
                "end\n");
            assertTrue(callsRemote(out, "call 'Kex.Mock.FS':'File'"), out);
            assertTrue(callsRemote(out, "call 'Kex.Mock.FS':'Directory'"), out);
            assertTrue(callsRemote(out, "call 'Kex.Mock.FS':'clear'"), out);
            assertFalse(callsRemote(out, "call 'kex_file':'mock_"), out);
        });

        it("FS primitives use the generic intrinsic module", []() {
            auto out = emit(
                "main do\n"
                "  Kex.Intrinsic.FS.file(\"a.txt\", \"hello\")\n"
                "  Kex.Intrinsic.FS.directory(\"cache\")\n"
                "  Kex.Intrinsic.FS.clear()\n"
                "end\n");
            assertTrue(callsRemote(out, "call 'kex_intrinsic_fs':'file'"), out);
            assertTrue(callsRemote(out, "call 'kex_intrinsic_fs':'directory'"), out);
            assertTrue(callsRemote(out, "call 'kex_intrinsic_fs':'clear'"), out);
        });

        it("Binary primitives call their intrinsic module", []() {
            auto out = emit(
                "main do\n"
                "  Kex.Intrinsic.Binary.take(Kex.Intrinsic.Binary.fromBytes([0, 1]), 1)\n"
                "end\n");
            assertTrue(callsRemote(out, "call 'kex_intrinsic_binary':'fromBytes'"), out);
            assertTrue(callsRemote(out, "call 'kex_intrinsic_binary':'take'"), out);
            assertFalse(contains(out, "binary_to_list"), out);
        });
    });

    describe("IR Core Erlang emitter — let bindings", []() {
        it("let binding becomes Core Erlang let <X> = ... in", []() {
            auto out = emit("main do\n  let x = 1\n  x\nend\n");
            assertTrue(contains(out, "let <X>"), out);
            assertTrue(contains(out, "in"), out);
        });

        it("multiple lets form a chain", []() {
            auto out = emit("main do\n  let x = 1\n  let y = 2\n  x\nend\n");
            auto first = out.find("let <X>");
            auto second = out.find("let <Y>");
            assertTrue(first != std::string::npos, "missing let <X>");
            assertTrue(second != std::string::npos, "missing let <Y>");
            assertTrue(first < second, "X should appear before Y");
        });
    });

    describe("IR Core Erlang emitter — if expressions", []() {
        it("if/else becomes a case on true/false atoms", []() {
            auto out = emit("main do\n  if true\n    1\n  else\n    2\n  end\nend\n");
            assertTrue(contains(out, "case"), out);
            assertTrue(contains(out, "'true'"), out);
            assertTrue(contains(out, "'false'"), out);
        });
    });

    // -----------------------------------------------------------------------
    // Compile-time expansion
    //
    // These two are the half of `compiled do` that spec/compiled_collapse.kex
    // CANNOT see. That spec proves collapsing does not change what a program
    // computes — which is exactly why it also passes when nothing collapses at
    // all, and why the codegen assertions have to live here.
    // -----------------------------------------------------------------------
    describe("compile-time expansion — chain collapse", []() {
        it("collapses a fully static compiled chain, and only that", []() {
            const std::string source = "module Boxes do\n"
                                       "  record Box do\n"
                                       "    total : Int = 0\n"
                                       "  end\n"
                                       "  compiled do\n"
                                       "    let of(n: Int) -> Box do\n"
                                       "      Box { total: n }\n"
                                       "    end\n"
                                       "    make Box do\n"
                                       "      let add(n: Int) -> Box do\n"
                                       "        Box { total: @total + n }\n"
                                       "      end\n"
                                       "      let scaled(by: Int) -> Int do\n"
                                       "        @total * by\n"
                                       "      end\n"
                                       "      let capped(e) -> Box do\n"
                                       "        Box { total: @total, extra: e }\n"
                                       "      end\n"
                                       "    end\n"
                                       "  end\n"
                                       "end\n"
                                       "\n"
                                       // A top-level binding, NOT a compiled constant. The sandbox
                                       // could evaluate it — which is exactly why it must not: this
                                       // one happens to be a literal, but the next one is
                                       // `Time.now()`, and baking that in changes the program.
                                       "let seed = 4\n"
                                       "\n"
                                       "main do\n"
                                       "  let a = Boxes.of(2).add(3).scaled(10)\n"
                                       "  let b = Boxes.of(seed).add(3).scaled(10)\n"
                                       "  a + b\n"
                                       "end\n";
            kex::Lexer lexer(source);
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            std::vector<kex::semantic::Diagnostic> diagnostics;
            assertTrue(kex::compiled::expand(program, diagnostics), "expansion should succeed");
            auto ext = stdlibExternal();
            auto out = emitted(lowerChecked(program, "collapse", {.externals = &ext})).source;

            // `a` is gone: the whole chain is the number it always was.
            assertTrue(
                out.find("50") != std::string::npos,
                "the static chain should survive as its literal value");
            // `b` is not, because `seed` is a runtime binding — so exactly one
            // of each builder call remains. An assertion of "no calls at all"
            // would pass just as well if collapse became over-eager and reached
            // through a name it has no business evaluating.
            assertEqual(
                countOccurrences(out, "apply 'add'"), size_t{1},
                "only the runtime chain should still call add");
            assertEqual(
                countOccurrences(out, "apply 'scaled'"), 1,
                "only the runtime chain should still call scaled");
        });

        it("collapses a builder given a map bound to a name", []() {
            // `let row = {...}` then `.values(row)` is how Slick wrote its
            // inserts, and to the collapser `row` was one opaque runtime
            // value: every such insert stayed a runtime chain. The binding's
            // keys are known, so it collapses like the map written in place;
            // a map that arrives as a parameter still cannot.
            const std::string source = "module Rows do\n"
                                       "  compiled do\n"
                                       "    let columns(row: {Atom: Any}) -> String = "
                                       "row.keys.map { |key| \"${key}\" }.join(\",\")\n"
                                       "  end\n"
                                       "end\n"
                                       "\n"
                                       "let bound(x: Integer, y: Integer) -> String do\n"
                                       "  let row = { a: x, b: y }\n"
                                       "  Rows.columns(row)\n"
                                       "end\n"
                                       "\n"
                                       "let given(row: {Atom: Any}) -> String = Rows.columns(row)\n"
                                       "\n"
                                       "main do\n"
                                       "  IO.printLine(bound(1, 2))\n"
                                       "  IO.printLine(given({ c: 3 }))\n"
                                       "end\n";
            kex::Lexer lexer(source);
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            std::vector<kex::semantic::Diagnostic> diagnostics;
            std::vector<kex::compiled::CollapseNote> report;
            kex::compiled::ExpandOptions options;
            options.report = &report;
            assertTrue(
                kex::compiled::expand(program, diagnostics, options), "expansion should succeed");
            int collapsed = 0;
            for (const auto& note : report) {
                collapsed += note.collapsed ? 1 : 0;
            }
            assertEqual(
                static_cast<int>(report.size()), 2, "both calls should be collapse candidates");
            assertEqual(collapsed, 1, "only the bound map should collapse");
            auto ext = stdlibExternal();
            auto out = emitted(lowerChecked(program, "collapse", {.externals = &ext})).source;
            assertEqual(
                countOccurrences(out, "apply 'Rows.columns'"), 1,
                "only the parameter's call should still run the builder");
        });

        it("collapses through a string argument and a nullary compiled function", []() {
            // Two things that both looked fine and both silently disabled
            // collapse for a whole class of builder:
            //
            //  - EVERY double-quoted string is flagged `interpolating`, with or
            //    without a `${...}` — so reading that flag as "value unknown"
            //    disqualified any chain taking a string at all.
            //  - `let empty() = ...` and `let empty = ...` are the same AST
            //    node but not the same thing. Read as a binding, the nullary
            //    FUNCTION was evaluated at compile time and its definition
            //    pruned, leaving its uses undefined.
            const std::string source = "module Boxes do\n"
                                       "  record Box do\n"
                                       "    total : Int = 0\n"
                                       "  end\n"
                                       "  compiled do\n"
                                       "    let empty() -> Box = Box {}\n"
                                       "    make Box do\n"
                                       "      let add(n: Int) -> Box do\n"
                                       "        Box { total: @total + n }\n"
                                       "      end\n"
                                       "      let tag(label: String) -> String do\n"
                                       "        \"${label}!\"\n"
                                       "      end\n"
                                       "    end\n"
                                       "  end\n"
                                       "end\n"
                                       "\n"
                                       "main do\n"
                                       "  Boxes.empty().add(9).tag(\"count\")\n"
                                       "end\n";
            kex::Lexer lexer(source);
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            std::vector<kex::semantic::Diagnostic> diagnostics;
            assertTrue(kex::compiled::expand(program, diagnostics), "expansion should succeed");
            auto ext = stdlibExternal();
            auto out = emitted(lowerChecked(program, "strings", {.externals = &ext})).source;

            assertEqual(countOccurrences(out, "apply 'add'"), 0, "the whole chain is static");
            assertEqual(
                countOccurrences(out, "apply 'tag'"), 0, "a string argument is a known value");
            assertEqual(
                countOccurrences(out, "apply 'empty'"), 0,
                "a nullary compiled function is callable and collapses");
        });

        // kexhq/kex#1637: a constant is inlined with its nullary variants
        // written by name, and those were taken for bindings of the running
        // program.
        it("knows the nullary variants a compiled constant holds", []() {
            const std::string source = "module Shop do\n"
                                       "  type Kind = Plain | Fancy(Int)\n"
                                       "  record Item do\n"
                                       "    kind : Kind = Plain\n"
                                       "    note : String? = None\n"
                                       "  end\n"
                                       "  compiled do\n"
                                       "    let item = Item { kind: Plain }\n"
                                       "    let rich = Item { kind: Fancy(3) }\n"
                                       "    make Item do\n"
                                       "      let label(extra: String) -> String do\n"
                                       "        \"${@kind} ${@note} ${extra}\"\n"
                                       "      end\n"
                                       "      let carry(extra) -> String do\n"
                                       "        \"${@note}!\"\n"
                                       "      end\n"
                                       "    end\n"
                                       "  end\n"
                                       "end\n"
                                       "\n"
                                       "main do\n"
                                       "  Shop.item.label(\"a\")\n"
                                       "  Shop.rich.label(\"b\")\n"
                                       // A `None` written here is still a placeholder, and must
                                       // not stand in for the one the constant holds.
                                       "  Shop.item.carry(None)\n"
                                       "end\n";
            kex::Lexer lexer(source);
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            std::vector<kex::semantic::Diagnostic> diagnostics;
            std::vector<kex::compiled::CollapseNote> report;
            kex::compiled::ExpandOptions options;
            options.report = &report;
            assertTrue(
                kex::compiled::expand(program, diagnostics, options), "expansion should succeed");
            assertEqual(static_cast<int>(report.size()), 3, "every chain is a candidate");
            for (const auto& note : report) {
                assertTrue(note.collapsed, note.reason);
            }
        });

        it("collapses a static expression whose outermost node is not a call", []() {
            // The first rule was "the terminal of a call chain", which left
            // `"0 " + Css.px(24)` building at runtime — both operands literal,
            // the result decidable, and the only reason it survived was that
            // the outermost node happened to be a `+`. Being fully determined
            // is the property that matters; the chain shape never was.
            const std::string source = "module Css do\n"
                                       "  compiled do\n"
                                       "    let px(n: Int) -> String = \"${n}px\"\n"
                                       "  end\n"
                                       "end\n"
                                       "\n"
                                       "main do\n"
                                       "  \"0 \" + Css.px(24)\n"
                                       "end\n";
            kex::Lexer lexer(source);
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            std::vector<kex::semantic::Diagnostic> diagnostics;
            assertTrue(kex::compiled::expand(program, diagnostics), "expansion should succeed");
            auto ext = stdlibExternal();
            auto out = emitted(lowerChecked(program, "concat", {.externals = &ext})).source;

            // "0 24px" as a single binary literal — the `+` is gone, and with
            // it the is_tuple dispatch guard that duplicated both operands.
            const std::string joined = "#<48>(8,1,'integer',['unsigned'|['big']]),"
                                       "#<32>(8,1,'integer',['unsigned'|['big']]),"
                                       "#<50>(8,1,'integer',['unsigned'|['big']]),"
                                       "#<52>(8,1,'integer',['unsigned'|['big']])";
            assertTrue(
                out.find(joined) != std::string::npos,
                "\"0 \" + Css.px(24) should be one literal \"0 24px\"");
            assertEqual(
                countOccurrences(out, "'kex_prelude':'+'"), 0,
                "no concatenation should survive to runtime");
        });

        it("carries a runtime value through as a placeholder", []() {
            // The point of placeholders: `note` only STORES what it is given,
            // so the chain collapses even though `seed` has no compile-time
            // value — and the reified literal refers back to `seed` where it
            // came to rest. `scaled` MULTIPLIES, so the second chain cannot,
            // and falls back to running.
            const std::string source = "module Boxes do\n"
                                       "  record Box do\n"
                                       "    total : Int = 0\n"
                                       "    extra : Int = 0\n"
                                       "  end\n"
                                       "  compiled do\n"
                                       "    let of(n: Int) -> Box do\n"
                                       "      Box { total: n }\n"
                                       "    end\n"
                                       "    make Box do\n"
                                       "      let note(e) -> Box do\n"
                                       "        Box { total: @total, extra: e }\n"
                                       "      end\n"
                                       "      let scaled(by: Int) -> Int do\n"
                                       "        @total * by\n"
                                       "      end\n"
                                       "      let capped(e) -> Box do\n"
                                       "        Box { total: @total, extra: e }\n"
                                       "      end\n"
                                       "    end\n"
                                       "  end\n"
                                       "end\n"
                                       "\n"
                                       // Upper-case, and top level: the shape that could only be a
                                       // qualifier if it appeared as a receiver.
                                       "let CAP = 9\n"
                                       "\n"
                                       "main do\n"
                                       "  let seed = 7\n"
                                       "  let carried = Boxes.of(2).note(seed)\n"
                                       "  let computed = Boxes.of(seed).scaled(3)\n"
                                       "  let upper = Boxes.of(3).capped(CAP)\n"
                                       "  (carried, computed, upper)\n"
                                       "end\n";
            kex::Lexer lexer(source);
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            std::vector<kex::semantic::Diagnostic> diagnostics;
            assertTrue(kex::compiled::expand(program, diagnostics), "expansion should succeed");
            auto ext = stdlibExternal();
            auto out = emitted(lowerChecked(program, "carried", {.externals = &ext})).source;

            // `carried` is the literal record with Seed still a REFERENCE —
            // not the value 7, which would bake in a runtime binding.
            // A record declared inside a module is tagged with its qualified
            // identity, so `Boxes.Box` cannot collide with a `Box` declared
            // in a sibling module.
            assertTrue(
                out.find("{'Boxes.Box', 2, Seed}") != std::string::npos,
                "a carried placeholder reifies back to its expression");
            // An UPPER-case binding is a placeholder too. It is ambiguous with
            // a module or type qualifier only in RECEIVER position, which
            // isCollapsible checks separately, so as an argument it rides
            // through like any other name.
            assertTrue(
                out.find("apply 'CAP'/0()") != std::string::npos,
                "an upper-case binding reifies back to a reference");
            assertEqual(
                countOccurrences(out, "apply 'capped'"), 0,
                "a chain taking an upper-case binding still collapses");
            assertEqual(countOccurrences(out, "apply 'note'"), 0, "the carrying chain collapses");
            // `computed` cannot: multiplying a placeholder has no answer.
            assertEqual(
                countOccurrences(out, "apply 'scaled'"), 1,
                "a chain that computes with a placeholder keeps running");
        });

        it("does not collapse an unrelated module's same-named function", []() {
            const std::string source =
                "module CompiledOwner do\n"
                "  compiled do\n"
                "    let collide() -> Int = 1\n"
                "  end\n"
                "end\n"
                "module RuntimeOwner do\n"
                "  let collide() -> String = ENV.get(\"KEX_COLLISION_TEST\", \"runtime\")\n"
                "end\n"
                "main do RuntimeOwner.collide() end\n";
            kex::Lexer lexer(source);
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            std::vector<kex::semantic::Diagnostic> diagnostics;
            std::vector<kex::compiled::CollapseNote> report;
            assertTrue(
                kex::compiled::expand(program, diagnostics, {.report = &report}),
                "expansion should succeed");
            assertTrue(
                report.empty(), "a bare-name collision must not opt runtime code into collapse");

            const kex::ast::MainBlock* main = nullptr;
            for (const auto& item : program.items) {
                if (const auto* found = std::get_if<std::unique_ptr<kex::ast::MainBlock>>(&item)) {
                    main = found->get();
                }
            }
            assertTrue(main && main->body.size() == 1, "main call should survive expansion");
            assertTrue(
                std::holds_alternative<kex::ast::DotCall>(main->body.front()->kind),
                "RuntimeOwner.collide must remain a runtime call");
        });
    });

    describe("compile-time expansion — no effects at compile time", []() {
        it("refuses an environment read while compiling, at the call", []() {
            // Compile-time code is pure (kexhq/kex#878): a build must not
            // depend on the shell it runs in. The variable is set, and still
            // not read.
            setenv("KEX_CODEGEN_BUILD_TAG", "baked", 1);
            const std::string source =
                "compiled do\n"
                "  let BUILD_TAG = ENV.get(\"KEX_CODEGEN_BUILD_TAG\", \"dev\")\n"
                "end\n"
                "\n"
                "main do\n"
                "  BUILD_TAG\n"
                "end\n";
            kex::Lexer lexer(source);
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            std::vector<kex::semantic::Diagnostic> diagnostics;
            const bool expanded = kex::compiled::expand(program, diagnostics);
            unsetenv("KEX_CODEGEN_BUILD_TAG");
            assertTrue(!expanded, "expansion should fail");
            assertEqual(diagnostics.size(), std::size_t{1}, "one diagnostic");
            assertTrue(
                diagnostics.front().code == kex::diag::Code::CompileTimeEffect,
                "the diagnostic should be KEXEC-0060: " + diagnostics.front().message);
            assertEqual(diagnostics.front().location.line, 2, "placed on the ENV.get line");
            assertTrue(
                diagnostics.front().message.find("Env.") != std::string::npos,
                "the message names the built-in: " + diagnostics.front().message);
        });
    });

    describe("compile-time expansion — reification", []() {
        it("writes a reified record's fields in declaration order", []() {
            // A record is a TUPLE on BEAM, so field order is ABI. Declared
            // order here is deliberately NOT alphabetical: `zebra` first,
            // `apple` last. Reifying alphabetically would read as correct
            // everywhere lowering resolves fields by name, and silently wrong
            // on the one path that takes them positionally.
            auto record = std::make_shared<kex::interpreter::Value>();
            kex::interpreter::RecordValue value;
            value.typeName = "Rev";
            value.fields["zebra"] = kex::interpreter::Value::integer(1);
            value.fields["middle"] = kex::interpreter::Value::integer(2);
            value.fields["apple"] = kex::interpreter::Value::integer(3);
            record->data = std::move(value);

            kex::compiled::RecordLayouts layouts;
            layouts["Rev"] = {"zebra", "middle", "apple"};

            std::string why;
            auto literal =
                kex::compiled::valueToLiteral(record, kex::SourceLocation{}, why, {&layouts});
            assertTrue(literal != nullptr, "a record should reify: " + why);
            const auto* construction = std::get_if<kex::ast::RecordConstruction>(&literal->kind);
            assertTrue(construction != nullptr, "reifies to a RecordConstruction");
            assertEqual(construction->fields.size(), std::size_t{3}, "every field survives");
            assertEqual(
                construction->fields[0].name, std::string("zebra"),
                "declaration order, not alphabetical");
            assertEqual(construction->fields[1].name, std::string("middle"), "");
            assertEqual(construction->fields[2].name, std::string("apple"), "");
        });

        it("falls back to a reproducible order for an unknown record", []() {
            auto record = std::make_shared<kex::interpreter::Value>();
            kex::interpreter::RecordValue value;
            value.typeName = "Unknown";
            value.fields["zebra"] = kex::interpreter::Value::integer(1);
            value.fields["apple"] = kex::interpreter::Value::integer(2);
            record->data = std::move(value);

            kex::compiled::RecordLayouts layouts; // deliberately empty
            std::string why;
            auto literal =
                kex::compiled::valueToLiteral(record, kex::SourceLocation{}, why, {&layouts});
            assertTrue(literal != nullptr, "still reifies: " + why);
            const auto* construction = std::get_if<kex::ast::RecordConstruction>(&literal->kind);
            assertTrue(construction != nullptr, "reifies to a RecordConstruction");
            // Alphabetical: the fields live in an unordered_map, and identical
            // builds must not emit different code.
            assertEqual(construction->fields[0].name, std::string("apple"), "");
            assertEqual(construction->fields[1].name, std::string("zebra"), "");
        });
    });

    describe("IR Core Erlang lowering — branch state", []() {
        it("adds no Core Erlang work for an unused implicit new binding", []() {
            auto out = emitIr(
                "record Point do\n"
                "  x : Integer\n"
                "end\n"
                "make Point do\n"
                "  let identity -> Point = this\n"
                "end\n",
                "new_cost");
            assertEqual(
                countOccurrences(out, "updateRecord"), std::size_t{0},
                "no record update helper is emitted");
            assertEqual(
                countOccurrences(out, "<new>"), std::size_t{0},
                "the receiver alias is compile-time only");
        });

        it("fully-overriding New emits byte-identically to explicit construction", []() {
            const std::string prefix = "record Point do\n"
                                       "  x : Integer\n"
                                       "  y : Integer\n"
                                       "end\n"
                                       "make Point do\n";
            auto viaNew = emitIr(
                prefix + "  let replaced(v: Integer) -> Point = New { x: v, y: v }\n"
                         "end\n",
                "new_full_override");
            auto explicitRecord = emitIr(
                prefix + "  let replaced(v: Integer) -> Point = Point { x: v, y: v }\n"
                         "end\n",
                "new_full_override");
            assertEqual(
                viaNew, explicitRecord, "New must not read this or materialize an intermediate");
        });

        it("preserves both reassigned variables after if and elif branches", []() {
            auto output = runIrOnBeam(
                "main do\n"
                "  var left = 3\n"
                "  var right = 5\n"
                "  if false\n"
                "    left = 9\n"
                "    right = 7\n"
                "  elif true\n"
                "    left = left + 2\n"
                "    right = right + 4\n"
                "  else\n"
                "    left = 1\n"
                "    right = 2\n"
                "  end\n"
                "  left * right\n"
                "end\n",
                "branch_state");
            assertEqual(output, std::string("45"));
        });

        it("preserves reassigned state after a match clause", []() {
            auto output = runIrOnBeam(
                "main do\n"
                "  var value = 10\n"
                "  match :two do\n"
                "    :one => value = 1\n"
                "    :two => value = value + 2\n"
                "  end\n"
                "  value\n"
                "end\n",
                "match_state");
            assertEqual(output, std::string("12"));
        });

        it("threads captured mutable state through each callbacks", []() {
            auto output = runIrOnBeam(
                "main do\n"
                "  var total = 0\n"
                "  [1, 2, 3].each do |n|\n"
                "    total = total + n\n"
                "  end\n"
                "  total\n"
                "end\n",
                "each_state");
            assertEqual(output, std::string("6"));
        });

        it("threads captured state through pair each callbacks", []() {
            auto output = runIrOnBeam(
                "main do\n"
                "  var total = 0\n"
                "  [(1, 2), (3, 4)].each do |left, right|\n"
                "    total = total + left\n"
                "  end\n"
                "  total\n"
                "end\n",
                "each_pair_state");
            assertEqual(output, std::string("4"));
        });

        it("matches literal fields in record-pattern function heads", []() {
            auto output = runIrOnBeam(
                "record Point do\n"
                "  x : Float\n"
                "  y : Float\n"
                "end\n"
                "make Point do\n"
                "  let origin?(@{ x: 0.0, y: 0.0 }) = true\n"
                "  let origin?(@{ }) = false\n"
                "end\n"
                "main do\n"
                "  origin?(Point { x: 0.0, y: 0.0 })\n"
                "end\n",
                "record_pattern");
            assertEqual(output, std::string("true"));
        });

        it("guards implicit record-function receivers by record type", []() {
            auto out = emit(
                "record Box do\n"
                "  value : Integer\n"
                "end\n"
                "make Box do\n"
                "  let unwrap = this.value\n"
                "end\n");
            assertTrue(callsRemote(out, "call 'erlang':'is_record'("), out);
            assertTrue(contains(out, "'Box', 2"), out);
        });

        it("lowers record layouts supplied by compiled interfaces", []() {
            std::vector<kex::ir::ExternalRecordLayout> records = {
                {"Response", {"status", "body"}},
            };
            auto output = emitWithExternalRecords(
                "main do\n"
                "  let response = Response { status: 200, body: \"ok\" }\n"
                "  response.body\n"
                "end\n",
                records);
            assertTrue(contains(output, "'Response'"), "external record tag should be lowered");
            assertTrue(
                callsRemote(output, "call 'erlang':'element'("),
                "external record field should use its compiled layout");
        });

        it("rejects indistinguishable conflicting record layouts", []() {
            std::vector<kex::ir::ExternalRecordLayout> records = {
                {"Shared", {"left", "right"}},
                {"Shared", {"right", "left"}},
            };
            bool rejected = false;
            try {
                (void)emitWithExternalRecords(
                    "main do Shared { left: 1, right: 2 }.left end\n", records);
            } catch (const kex::ir::LowerError& error) {
                rejected = contains(error.what(), "ambiguous record layout for field");
            }
            assertTrue(rejected, "a field read cannot choose between identical tags and sizes");
        });

        it("names an AST node as the source tree does, not mangled (#701)", []() {
            assertEqual(kex::ir::astNodeName(typeid(kex::ast::LetExpr)), std::string("LetExpr"));
            assertEqual(
                kex::ir::astNodeName(typeid(kex::ast::TrailingIf)), std::string("TrailingIf"));
        });

        it("separates free calls from receiver calls of the same name and arity", []() {
            auto core = emitIr(
                "record Widget do value : Integer end\n"
                "make Widget do\n"
                "  let foo(extra: Integer) -> Integer = @value * extra\n"
                "end\n"
                "let foo(x: Integer, y: Integer) -> Integer = x + y\n"
                "main do foo(2, 3) end\n",
                "free_function_collision");
            assertTrue(contains(core, "foo$free"), core);
            assertTrue(contains(core, "foo/Widget"), core);
            assertTrue(contains(core, "'foo'/2"), core);
        });

        it("defers unknown free-function errors until the function is called", []() {
            auto output = runIrOnBeam(
                "let unused() = missingFunction()\n"
                "main do\n"
                "  42\n"
                "end\n",
                "unknown_function");
            assertEqual(output, std::string("42"));
        });

        it("defers an unsupported IO call until it is executed", []() {
            auto output = runIrOnBeam(
                "foul unused(path) = IO.read(path)\n"
                "main do\n"
                "  42\n"
                "end\n",
                "unsupported_io");
            assertEqual(output, std::string("42"));
        });

        it("lowers System.exit through companion module", []() {
            auto core = emitIr(
                "foul stop(code) = System.exit(code)\n"
                "main do 42 end\n",
                "system_exit");
            assertTrue(callsRemote(core, "call 'Kex.System':'exit'"), core);
        });

        it("defers an unknown namespace call until it is executed", []() {
            auto output = runIrOnBeam(
                "foul unused(value) = Config.parse(value)\n"
                "main do\n"
                "  42\n"
                "end\n",
                "unknown_namespace");
            assertEqual(output, std::string("42"));
        });

        it("defers an unsupported UFCS call until it is executed", []() {
            auto output = runIrOnBeam(
                "foul unused(value) = value.notImplemented { |x| x }\n"
                "main do\n"
                "  42\n"
                "end\n",
                "unsupported_ufcs");
            assertEqual(output, std::string("42"));
        });

        it("returns Optional from universal conversions on BEAM", []() {
            assertEqual(
                runIrOnBeam("main do \"42\".to(Integer) end\n", "to_optional_success"),
                std::string("{'Just',42}"));
            assertEqual(
                runIrOnBeam("main do \"42x\".to(Integer) end\n", "to_optional_failure"),
                std::string("'None'"));
            assertEqual(
                runIrOnBeam("main do 42.to(String) end\n", "to_string_optional"),
                std::string("{'Just',<<\"42\">>}"));
        });

        it("resolves qualified module function calls", []() {
            auto output = runIrOnBeam(
                "module Util do\n"
                "  let double(n) = n * 2\n"
                "end\n"
                "main do\n"
                "  Util.double(21)\n"
                "end\n",
                "module_function");
            assertEqual(output, std::string("42"));
        });

        it("maps each Kex module to a separate BEAM module", []() {
            kex::Lexer lexer(
                "module Util do\n"
                "  let double(n) = n * 2\n"
                "  private do\n"
                "    let hidden() = 0\n"
                "  end\n"
                "end\n"
                "main do Util.double(21) end\n");
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            auto modules = lowerModulesChecked(program, "module_mapping");
            assertEqual(modules.size(), size_t{2});
            assertEqual(modules[0].name, std::string("kex_module_mapping"));
            assertEqual(modules[1].name, std::string("Kex.Util"));
            assertEqual(modules[1].functions.size(), size_t{2});
            assertEqual(modules[1].functions[0].name, std::string("double"));
            assertTrue(modules[1].functions[0].exported);
            assertEqual(modules[1].functions[1].name, std::string("hidden"));
            assertFalse(modules[1].functions[1].exported);
            auto globalCore = emitted(std::move(modules[0])).source;
            assertTrue(callsRemote(globalCore, "call 'Kex.Util':'double'"), globalCore);
        });

        it("passes compiled interfaces through split-module lowering", []() {
            kex::Lexer lexer("main do Web.Response.text(\"ok\") end\n");
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            kex::ir::ExternalModules external;
            external.nameToAtom["Web.Response"] = "Kex.Web.Response";
            external.exportToBeamFn["Web.Response.text"] = "text";
            external.exportArity["Web.Response.text"] = 1;
            // What the checker reads of the same module, so it names the call.
            auto interfaces = testInterfaces();
            kex::semantic::ImportedModuleInterface response;
            response.sourceModule = "Web.Response";
            response.backendModule = "Kex.Web.Response";
            kex::semantic::ImportedFunction text;
            text.sourceName = "text";
            text.backendModule = "Kex.Web.Response";
            text.backendFunction = "text";
            text.backendArity = 1;
            text.signature = {
                "text", {kex::semantic::Type::string()}, kex::semantic::Type::string()};
            response.exports["text"].push_back(std::move(text));
            interfaces.modules["Web.Response"] = std::move(response);

            auto modules = lowerModulesChecked(
                program, "external_split", {.externals = &external}, &interfaces);
            auto globalCore = emitted(std::move(modules[0])).source;

            assertTrue(callsRemote(globalCore, "call 'Kex.Web.Response':'text'"), globalCore);
        });

        it("routes companion calls to file-global functions through the entry", []() {
            kex::Lexer lexer(
                "let normalize(n) = n + 1\n"
                "module Util do\n"
                "  let adjusted(n) = normalize(n)\n"
                "end\n");
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            auto modules = lowerModulesChecked(program, "global_helper");
            assertEqual(modules.size(), size_t{2});
            auto companionCore = emitted(std::move(modules[1])).source;
            assertTrue(
                callsRemote(companionCore, "call 'kex_global_helper':'normalize'"), companionCore);
        });

        it("top-level using resolves to cross-module call", []() {
            kex::Lexer lexer(
                "module Utils do\n"
                "  let double(n) = n * 2\n"
                "end\n"
                "using Utils, only: [double]\n"
                "main do double(10) end\n");
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            auto modules = lowerModulesChecked(program, "top_using");
            auto globalCore = emitted(std::move(modules[0])).source;
            assertTrue(callsRemote(globalCore, "call 'Kex.Utils':'double'"), globalCore);
        });

        it("top-level using enables UFCS for imported functions", []() {
            auto output = runIrOnBeam(
                "module Utils do\n"
                "  let double(n) = n * 2\n"
                "end\n"
                "using Utils, only: [double]\n"
                "main do 10.double end\n",
                "using_ufcs_cross_module");
            assertEqual(output, std::string("20"));
        });

        it("using inside module body resolves to cross-module call", []() {
            auto output = runIrOnBeam(
                "module Utils do\n"
                "  let double(n) = n * 2\n"
                "end\n"
                "module App do\n"
                "  using Utils, only: [double]\n"
                "  let compute(x) = double(x) + 1\n"
                "end\n"
                "main do App.compute(10) end\n",
                "using_cross_module");
            assertEqual(output, std::string("21"));
        });

        it("resolves a using alias in BEAM codegen", []() {
            auto output = runIrOnBeam(
                "module Utils do\n"
                "  let double(n) = n * 2\n"
                "end\n"
                "module App do\n"
                "  using Utils, as: Tools\n"
                "  let compute(x) = Tools.double(x) + 1\n"
                "end\n"
                "main do App.compute(10) end\n",
                "using_alias_cross_module");
            assertEqual(output, std::string("21"));
        });

        it("keeps expression-level using aliases scoped", []() {
            auto output = runIrOnBeam(
                "module Utils do\n"
                "  let double(n) = n * 2\n"
                "end\n"
                "let compute(x) do\n"
                "  using Utils, as: Tools do\n"
                "    Tools.double(x)\n"
                "  end\n"
                "end\n"
                "main do compute(21) end\n",
                "using_alias_scoped");
            assertEqual(output, std::string("42"));
        });

        it("resolves hierarchical re-exports in BEAM codegen", []() {
            auto output = runIrOnBeam(
                "module Math do\n"
                "  let double(n) = n * 2\n"
                "end\n"
                "module Toolkit do\n"
                "  export Math, only: [double]\n"
                "end\n"
                "main do Toolkit.Math.double(21) end\n",
                "module_hierarchical_export");
            assertEqual(output, std::string("42"));
        });

        it("nested module calls resolve relative to the enclosing module", []() {
            auto output = runIrOnBeam(
                "module Http do\n"
                "  module Router do\n"
                "    let get() = 41\n"
                "  end\n"
                "  let route() = Router.get() + 1\n"
                "end\n"
                "main do Http.route() end\n",
                "nested_module_relative");
            assertEqual(output, std::string("42"));

            kex::Lexer lexer(
                "module Http do\n"
                "  module Router do\n"
                "    let get() = 41\n"
                "  end\n"
                "  let route() = Router.get() + 1\n"
                "end\n"
                "main do Http.route() end\n");
            kex::Parser parser(lexer.tokenizeAll());
            auto program = parser.parseProgram();
            auto modules = lowerModulesChecked(program, "nested_module_relative");
            assertEqual(modules.size(), size_t{3});
            assertEqual(modules[1].name, std::string("Kex.Http"));
            assertEqual(modules[2].name, std::string("Kex.Http.Router"));
        });

        it("does not block main on nested declaration-only module items", []() {
            auto output = runIrOnBeam(
                "module Schema do\n"
                "  record Entry do\n"
                "    value : Integer\n"
                "  end\n"
                "  module Internal do\n"
                "    make Entry do\n"
                "      let doubled() = @value * 2\n"
                "    end\n"
                "  end\n"
                "end\n"
                "main do\n"
                "  42\n"
                "end\n",
                "module_declarations");
            assertEqual(output, std::string("42"));
        });
    });

    describe("IR Core Erlang emitter — function definitions", []() {
        it("single-clause function emits fun with correct arity", []() {
            auto out =
                emit("let double(n: Integer) -> Integer = n * 2\nmain do\n  double(3)\nend\n");
            assertTrue(contains(out, "'double'/1"), out);
            assertTrue(contains(out, "fun (N)"), out);
        });

        it("function body uses its normalized parameter directly", []() {
            auto out =
                emit("let double(n: Integer) -> Integer = n * 2\nmain do\n  double(3)\nend\n");
            assertTrue(callsRemote(out, "call 'erlang':'*'(N, 2)"), out);
        });

        it("zero-arity function emits fun ()", []() {
            auto out = emit("let answer -> Integer = 42\nmain do\n  answer\nend\n");
            assertTrue(contains(out, "'answer'/0"), out);
        });
    });

    describe("IR Core Erlang emitter — constants", []() {
        it("builds a constant that calls a function once", []() {
            auto out = emit(
                "let SQUARES = [1, 2, 3].map { |n| n * n }\nmain do\n  IO.inspect(SQUARES)\nend\n");
            const auto squares = bodyOf(out, "SQUARES");
            assertTrue(contains(squares, "call 'persistent_term':'get'"), squares);
            assertTrue(contains(squares, "call 'persistent_term':'put'"), squares);
            const auto main = bodyOf(out, "main");
            assertTrue(!contains(main, "persistent_term"), main);
        });

        it("leaves a constant of data alone, which erlc makes a literal", []() {
            auto out = emit("let PAIR = (1, [2, 3])\nmain do\n  IO.inspect(PAIR)\nend\n");
            const auto pair = bodyOf(out, "PAIR");
            assertTrue(!contains(pair, "persistent_term"), pair);
        });

        it("builds a constructor written with its module in place", []() {
            auto out = emit(
                "module Paint do\n  type Colour = Red | Mixed(Integer)\nend\n\n"
                "let COLOURS = [Paint.Red, Paint.Mixed(1)]\nmain do\n  IO.inspect(COLOURS)\nend\n");
            const auto colours = bodyOf(out, "COLOURS");
            assertTrue(
                contains(colours, "{'Paint.Mixed', 1}") && contains(colours, "'Paint.Red'"),
                colours);
            assertTrue(!contains(colours, "call ") && !contains(colours, "apply "), colours);
        });
    });

    describe("IR Core Erlang emitter — tuples and lists", []() {
        it("tuple literal emits {...}", []() {
            auto out = emit("main do\n  (1, 2, 3)\nend\n");
            assertTrue(contains(out, "{1, 2, 3}"), out);
        });

        it("empty list emits []", []() {
            auto out = emit("main do\n  []\nend\n");
            assertTrue(contains(out, "[]"), out);
        });

        it("list literal emits [...]", []() {
            auto out = emit("main do\n  [1, 2, 3]\nend\n");
            assertTrue(contains(out, "[1, 2, 3]"), out);
        });

        it("writes a map literal with literal keys as a Core map", []() {
            // erlc folds `~{...}~` of constants into one literal, where it ran
            // `maps:from_list` on every evaluation.
            auto out = emit("let TABLE = { \"a\": 1, \"b\": (2, [3]) }\nmain do\n  TABLE\nend\n");
            const auto table = bodyOf(out, "TABLE");
            assertTrue(contains(table, "~{") && !contains(table, "from_list"), table);
        });

        it("writes a compile-time map as a Core map, whatever its keys", []() {
            const auto table = [](const std::string& entries) {
                kex::Lexer lexer(
                    "module Tables do\n  compiled do\n    let TABLE = Map.from([" + entries +
                    "])\n  end\nend\nmain do\n  Tables.TABLE\nend\n");
                kex::Parser parser(lexer.tokenizeAll());
                auto program = parser.parseProgram();
                std::vector<kex::semantic::Diagnostic> diagnostics;
                assertTrue(kex::compiled::expand(program, diagnostics), "expansion should succeed");
                auto external = stdlibExternal();
                return emitted(lowerChecked(program, "tables", {.externals = &external})).source;
            };
            // Left to the runtime, the table was built again for each lookup.
            for (const auto* entries :
                 {"(1, 2), (-3, 4)", "(2.5, 1)", "('a', 1), ('b', 2)", "(None, 1), (Just(1), 2)"}) {
                const auto out = table(entries);
                assertTrue(!contains(out, "fromEntries"), out);
            }
            // 1.0 is the key 1, which the runtime works out.
            const auto out = table("(1.0, 2)");
            assertTrue(contains(out, "fromEntries"), out);
        });
    });

    describe("IR Core Erlang emitter — match expressions", []() {
        it("match emits case with when 'true' guards", []() {
            auto out =
                emit("main do\n  match 1 do\n    1 => \"one\"\n    _ => \"other\"\n  end\nend\n");
            assertTrue(contains(out, "case"), out);
            assertTrue(contains(out, "when 'true'"), out);
        });

        it("tuple subject remains a tuple in the case expression", []() {
            auto out = emit(
                "main do\n  match (1, 2) do\n    (1, 2) => true\n    (_, _) => false\n "
                " end\nend\n");
            assertTrue(contains(out, "case {1, 2}"), out);
            // The pattern stays a 2-tuple; its numeric elements bind fresh
            // vars compared with `==` in the guard, so `0` matches `0.0`.
            assertTrue(contains(out, "{_Nc0, _Nc1} when"), out);
            assertTrue(contains(out, "'=='(_Nc0, 1)"), out);
            assertTrue(contains(out, "'=='(_Nc1, 2)"), out);
        });

        it("no semicolons between match clauses", []() {
            auto out =
                emit("main do\n  match 1 do\n    1 => \"one\"\n    _ => \"other\"\n  end\nend\n");
            assertTrue(contains(out, "->"), "output should contain arrows");
            // Extract the case body and assert no semicolons between clauses
            auto caseStart = out.find("case ");
            auto caseEnd = out.find("end", caseStart);
            assertTrue(caseStart != std::string::npos, "should have case");
            auto caseText = out.substr(caseStart, caseEnd - caseStart);
            assertFalse(contains(caseText, ";"), "no semicolons between case clauses");
        });
    });

    describe("IR Core Erlang emitter — string interpolation", []() {
        it("plain string emits as a UTF-8 binary", []() {
            auto out = emit("main do\n  \"hello\"\nend\n");
            assertTrue(contains(out, "#<104>"), out);
        });

        it("calls a capability directly where no context is in scope", []() {
            auto out = emit(
                "capability Clock do\n  foul now() -> Integer = 1\nend\n"
                "main do\n  IO.printLine(Clock.now())\nend\n");
            // Nothing can have replaced Clock here: no lookup, no dispatch,
            // and no empty map built for the context (kexhq/kex#675, #665).
            assertFalse(contains(out, "dispatch_function"), out);
            assertFalse(contains(out, "maps':'new'"), out);
            assertTrue(contains(out, "~{}~"), out);
        });

        it("keeps the capability lookup inside a with", []() {
            auto out = emit(
                "capability Clock do\n  foul now() -> Integer = 1\nend\n"
                "record Fixed do\n  at : Integer\nend\n"
                "make Fixed, implement: Clock do\n  foul now() -> Integer = @at\nend\n"
                "main do\n  with Clock = Fixed { at: 2 } do\n    IO.printLine(Clock.now())\n  "
                "end\nend\n");
            assertTrue(contains(out, "dispatch_function"), out);
        });

        it("keeps the capability lookup in a function given a context", []() {
            auto out = emit(
                "capability Clock do\n  foul now() -> Integer = 1\nend\n"
                "foul stamp() -> Integer = Clock.now()\n"
                "main do\n  IO.printLine(stamp())\nend\n");
            assertTrue(contains(out, "dispatch_function"), out);
        });

        it("interpolated string is one binary construction", []() {
            auto out = emit("main do\n  let n = 42\n  \"value: ${n}\"\nend\n");
            // The text's bytes, then the hole's showValue whole: a binary.
            assertTrue(contains(out, "#<32>(8,1,'integer',['unsigned'|['big']]),#<"), out);
            assertTrue(contains(out, ">('all',8,'binary',"), out);
            assertFalse(contains(out, "kex_io':'interpolate'"), out);
            // Each hole's showValue is already a binary: it is not taken
            // through to_string, a list of characters, on its way in.
            assertFalse(contains(out, "kex_io':'to_string'"), out);
        });

        it("interpolated string starting with a hole is built the same way", []() {
            auto out = emit("main do\n  let n = 42\n  \"${n}!\"\nend\n");
            // The hole whole, then the text's `!`.
            assertTrue(contains(out, ">('all',8,'binary',['unsigned'|['big']]),#<33>(8,1,"), out);
        });

        it("raw backtick strings bypass interpolation lowering", []() {
            auto out = emit(
                "main do\n"
                "  let n = 42\n"
                "  `value: ${n}`\n"
                "end\n");
            assertFalse(contains(out, "kex_io':'to_string'"), out);
            assertFalse(contains(out, "kex_io':'interpolate'"), out);
        });

        it("lowers a raw tag to the uniform two-list ABI", []() {
            auto out = emit(
                "let rawTag(parts, values) = parts\n"
                "main do\n"
                "  rawTag`hello`\n"
                "end\n");
            assertTrue(contains(out, "apply 'rawTag'/2"), out);
            assertTrue(contains(out, "#<104>(8,1"), out);
            assertTrue(contains(out, "#<111>(8,1"), out);
        });

        it("lowers parser-level interpolating backticks", []() {
            auto out = emit(
                "main do\n"
                "  $`answer: ${40 + 2}`\n"
                "end\n");
            assertTrue(contains(out, ">('all',8,'binary',"), out);
        });

        it("passes raw values through an interpolating tag ABI", []() {
            auto out = emit(
                "let inspectTag(parts, values) = values\n"
                "main do\n"
                "  inspectTag$`answer: ${40 + 2}`\n"
                "end\n");
            assertTrue(contains(out, "apply 'inspectTag'/2"), out);
            assertTrue(contains(out, "erlang':'+'"), out);
            assertFalse(contains(out, "kex_io':'to_string'"), out);
        });
    });

    describe("IR Core Erlang emitter — receiver-function dispatch", []() {
        it("does not treat an external module export as a receiver function", []() {
            kex::ir::ExternalModules external;
            external.nameToAtom["Numbers"] = "kex_numbers";
            external.exportToBeamFn["Numbers.doubled"] = "doubled";
            external.exportArity["Numbers.doubled"] = 1;

            auto out = emitWithExternal("main do\n  let x = 21\n  x.doubled\nend\n", external);
            assertTrue(!callsRemote(out, "call 'kex_numbers':'doubled'"), out);
        });

        it("routes only declared external receiver functions", []() {
            kex::ir::ExternalModules external;
            external.receiverFunctions["doubled"].push_back({"kex_numbers", "doubled", 1});

            auto out = emitWithExternal("main do\n  let x = 21\n  x.doubled\nend\n", external);
            assertTrue(callsRemote(out, "call 'kex_numbers':'doubled'"), out);
        });

        it("routes overloaded operators from external receiver interfaces", []() {
            kex::ir::ExternalModules external;
            external.receiverFunctions["/"].push_back({"kex_units", "divide_measure", 2});

            auto out = emitWithExternal("main do\n  left / right\nend\n", external);
            assertTrue(callsRemote(out, "call 'kex_units':'divide_measure'"), out);
        });

        it("resolves bare named-arg calls through external module fallback", []() {
            kex::ir::ExternalModules external;
            external.nameToAtom["Stream"] = "Kex.Stream";
            external.exportToBeamFn["Stream.Sequence"] = "Sequence";
            external.exportArity["Stream.Sequence"] = 2;
            external.exportParamNames["Stream.Sequence"] = {"from", "step"};

            auto out = emitWithExternal("main do Sequence(from: 0) { |n| n + 1 } end\n", external);
            assertTrue(callsRemote(out, "call 'Kex.Stream':'Sequence'"), out);
        });

        it("lowers the exact receiver target selected by semantic type", []() {
            kex::semantic::ImportedInterfaces interfaces;
            kex::semantic::ImportedFunction integerTarget;
            integerTarget.sourceName = "describe";
            integerTarget.backendModule = "Kex.Numbers";
            integerTarget.backendFunction = "describe_integer";
            integerTarget.backendArity = 1;
            integerTarget.signature = {
                "describe", {kex::semantic::Type::integer()}, kex::semantic::Type::string()};
            interfaces.receiverFunctions["describe"].push_back(std::move(integerTarget));

            kex::semantic::ImportedFunction stringTarget;
            stringTarget.sourceName = "describe";
            stringTarget.backendModule = "Kex.Strings";
            stringTarget.backendFunction = "describe_string";
            stringTarget.backendArity = 1;
            stringTarget.signature = {
                "describe", {kex::semantic::Type::string()}, kex::semantic::Type::string()};
            interfaces.receiverFunctions["describe"].push_back(std::move(stringTarget));

            auto out = emitWithResolvedCalls("main do 42.describe end\n", interfaces);

            assertTrue(callsRemote(out, "call 'Kex.Numbers':'describe_integer'(42)"), out);
            assertFalse(callsRemote(out, "call 'Kex.Strings':'describe_string'"), out);
        });

        it("mangles local argument overloads with slash signatures", []() {
            kex::semantic::ImportedInterfaces interfaces;
            auto out = emitWithResolvedCalls(
                "record Box do value : Integer end\n"
                "make Box do\n"
                "  let render(s: String) = s\n"
                "  let render(n: Integer) = \"${n}\"\n"
                "end\n"
                "main do\n"
                "  let b = Box { value: 1 }\n"
                "  b.render(\"!\")\n"
                "  b.render(2)\n"
                "end\n",
                interfaces);
            assertTrue(contains(out, "'render/Box,String'/2"), out);
            assertTrue(contains(out, "'render/Box,Integer'/2"), out);
            assertFalse(contains(out, "render__Box"), out);
        });

        it("keeps dotted module members distinct from slash overloads", []() {
            kex::semantic::ImportedInterfaces interfaces;
            auto out = emitWithResolvedCalls(
                "module A.B do\n"
                "  let render(value: String) = value\n"
                "end\n"
                "record Box do value : Integer end\n"
                "make Box do\n"
                "  let render(value: String) = value\n"
                "  let render(value: Integer) = \"${value}\"\n"
                "end\n"
                "main do\n"
                "  let box = Box { value: 1 }\n"
                "  A.B.render(\"module\")\n"
                "  box.render(\"function\")\n"
                "end\n",
                interfaces);
            assertTrue(contains(out, "'A.B.render'/1"), out);
            assertTrue(contains(out, "'render/Box,String'/2"), out);
            assertFalse(contains(out, "A__B__render"), out);
        });

        it("orders named args for the receiver target selected by semantics", []() {
            kex::semantic::ImportedInterfaces interfaces;
            kex::semantic::ImportedFunction scaled;
            scaled.sourceName = "scaled";
            scaled.backendModule = "Kex.Numbers";
            scaled.backendFunction = "scaled";
            scaled.backendArity = 2;
            scaled.paramNames = {"factor"};
            scaled.signature = {
                "scaled",
                {kex::semantic::Type::integer(), kex::semantic::Type::integer()},
                kex::semantic::Type::integer()};
            interfaces.receiverFunctions["scaled"].push_back(std::move(scaled));

            auto out = emitWithResolvedCalls("main do 7.scaled(factor: 6) end\n", interfaces);

            assertTrue(callsRemote(out, "call 'Kex.Numbers':'scaled'(7, 6)"), out);
        });

        it("lowers an imported namespace target without a receiver argument", []() {
            kex::semantic::ImportedInterfaces interfaces;
            kex::semantic::ImportedModuleInterface response;
            response.sourceModule = "Web.Response";
            response.backendModule = "Kex.Web.Response";
            kex::semantic::ImportedFunction text;
            text.sourceName = "text";
            text.backendModule = "Kex.Web.Response";
            text.backendFunction = "make_text";
            text.backendArity = 1;
            text.signature = {
                "text", {kex::semantic::Type::string()}, kex::semantic::Type::named("Response")};
            response.exports["text"].push_back(std::move(text));
            interfaces.modules["Web.Response"] = std::move(response);

            auto out = emitWithResolvedCalls("main do Web.Response.text(\"ok\") end\n", interfaces);

            assertTrue(callsRemote(out, "call 'Kex.Web.Response':'make_text'("), out);
            assertFalse(contains(out, "'make_text'('Web.Response'"), out);
        });

        it("routes a declared block receiver function without a compiler name", []() {
            auto out = emitWithPrelude(
                "main do\n  let x = [1]\n  x.transform { |item| item }\nend\n", {"transform"});
            assertTrue(callsPrelude(out, "transform"), out);
        });

        it("routes migrated list receiver functions through their Kex declarations", []() {
            struct Case {
                const char* name;
                const char* expression;
            };
            const std::vector<Case> cases = {
                {"first", "xs.first"}, {"second", "xs.second"}, {"third", "xs.third"},
                {"rest", "xs.rest"},   {"push", "xs.push(4)"},  {"indexOf", "xs.indexOf(2)"},
            };
            for (const auto& item : cases) {
                auto source =
                    std::string("main do\n  let xs = [1,2,3]\n  ") + item.expression + "\nend\n";
                auto out = emitWithPrelude(source, {item.name});
                assertTrue(callsPrelude(out, item.name), out);
            }
        });

        it("routes migrated numeric receiver functions through Kex", []() {
            struct Case {
                const char* name;
                const char* expression;
            };
            const std::vector<Case> cases = {
                {"even?", "value.even?"}, {"odd?", "value.odd?"}, {"modulo", "value.modulo(2)"},
                {"abs", "value.abs"},     {"sqrt", "value.sqrt"},
            };
            for (const auto& item : cases) {
                auto source =
                    std::string("main do\n  let value = 4\n  ") + item.expression + "\nend\n";
                auto out = emitWithPrelude(source, {item.name});
                assertTrue(callsPrelude(out, item.name), out);
            }
        });

        it("routes Optional and Result predicates through Kex", []() {
            struct Case {
                const char* name;
                const char* expression;
            };
            const std::vector<Case> cases = {
                {"none?", "None.none?"},
                {"present?", "Just(1).present?"},
                {"ok?", "Ok(1).ok?"},
                {"error?", "Error(:failed).error?"},
            };
            for (const auto& item : cases) {
                auto source = std::string("main do\n  ") + item.expression + "\nend\n";
                auto out = emitWithPrelude(source, {item.name});
                assertTrue(callsPrelude(out, item.name), out);
            }
        });

        it("routes migrated collection and process predicates through Kex", []() {
            struct Case {
                const char* name;
                const char* expression;
            };
            const std::vector<Case> cases = {
                {"contains?", "[1,2,3].contains?(2)"},
                {"empty?", "[].empty?"},
                {"in?", "2.in?([1,2,3])"},
                {"alive?", "self().alive?"},
            };
            for (const auto& item : cases) {
                auto source = std::string("main do\n  ") + item.expression + "\nend\n";
                auto out = emitWithPrelude(source, {item.name});
                assertTrue(callsPrelude(out, item.name), out);
            }
        });

        it("routes zero-argument count through Kex", []() {
            auto out = emitWithPrelude("main do\n  [1,2,3].count\nend\n", {"count"});
            assertTrue(callsPrelude(out, "count"), out);
        });

        it("modulo routes through kex_prelude", []() {
            auto out = emitWithPrelude("main do\n  let x = 5\n  x.modulo(3)\nend\n", {"modulo"});
            assertTrue(callsPrelude(out, "modulo"), out);
        });

        it("even? routes through kex_prelude", []() {
            auto out = emitWithPrelude("main do\n  let x = 4\n  x.even?\nend\n", {"even?"});
            assertTrue(callsPrelude(out, "even?"), out);
        });

        it("each binds lambda and calls lists:foreach", []() {
            auto out =
                emitWithPrelude("main do\n  [1,2,3].each { |x| IO.printLine(x) }\nend\n", {"each"});
            assertTrue(callsPrelude(out, "each"), out);
        });

        it("map routes to kex_prelude", []() {
            auto out = emitWithPrelude("main do\n  [1,2,3].map { |x| x }\nend\n", {"map"});
            assertTrue(callsPrelude(out, "map"), out);
        });

        it("filter routes to kex_prelude", []() {
            auto out = emitWithPrelude("main do\n  [1,2,3].filter { |x| true }\nend\n", {"filter"});
            assertTrue(callsPrelude(out, "filter"), out);
        });

        it("push routes through kex_prelude", []() {
            auto out = emitWithPrelude("main do\n  let xs = [1]\n  xs.push(2)\nend\n", {"push"});
            assertTrue(callsPrelude(out, "push"), out);
        });
    });

    describe("IR Core Erlang emitter — process primitives", []() {
        it("spawn emits erlang:spawn with a 0-arity fun", []() {
            auto out = emit(
                "# kex: no-check\n"
                "foul go do\n"
                "  spawn do IO.printLine(\"child\") end\n"
                "end\n"
                "main do go() end\n");
            assertTrue(callsRemote(out, "call 'erlang':'spawn'"), out);
        });

        it("receive emits native Core Erlang receive with after infinity", []() {
            auto out = emit(
                "# kex: no-check\n"
                "foul loop do\n"
                "  receive do\n"
                "    :stop => IO.printLine(\"done\")\n"
                "  end\n"
                "end\n"
                "main do spawn do loop() end end\n");
            assertTrue(contains(out, "receive"), out);
            assertTrue(contains(out, "after 'infinity'"), out);
        });

        it("receive with timeout emits after clause with the given timeout", []() {
            auto out = emit(
                "# kex: no-check\n"
                "foul waitOne do\n"
                "  receive do\n"
                "    :ok => IO.printLine(\"got it\")\n"
                "  after timeout: 1000\n"
                "    IO.printLine(\"timeout\")\n"
                "  end\n"
                "end\n"
                "main do waitOne() end\n");
            assertTrue(contains(out, "receive"), out);
            assertTrue(contains(out, "after 1000"), out);
        });

        it("pid.send(msg) routes through the source receiver function", []() {
            auto out = emitWithPrelude(
                "# kex: no-check\n"
                "foul go(pid) do\n"
                "  pid.send(:ping)\n"
                "end\n"
                "main do go(self()) end\n",
                {"send"});
            assertTrue(callsPrelude(out, "send"), out);
        });

        // Bare `send(pid, msg)` is `pid.send(msg)` by UFCS: lowering no
        // longer turns the spelling into erlang:send itself.
        it("send(pid, msg) routes through the source receiver function", []() {
            auto out = emitWithPrelude(
                "# kex: no-check\n"
                "foul go(pid) do\n"
                "  send(pid, :ping)\n"
                "end\n"
                "main do go(self()) end\n",
                {"send"});
            assertTrue(callsPrelude(out, "send"), out);
            assertTrue(!callsRemote(out, "call 'erlang':'send'"), out);
        });

        it("pid link operations route through source receiver functions", []() {
            auto out = emitWithPrelude(
                "# kex: no-check\n"
                "foul go(pid) do\n"
                "  pid.link()\n"
                "  pid.unlink()\n"
                "end\n"
                "main do go(self()) end\n",
                {"link", "unlink"});
            assertTrue(callsPrelude(out, "link"), out);
            assertTrue(callsPrelude(out, "unlink"), out);
        });

        it("pid.alive?() routes through kex_prelude", []() {
            auto out = emitWithPrelude(
                "# kex: no-check\n"
                "foul check(pid) do pid.alive?() end\n"
                "main do check(self()) end\n",
                {"alive?"});
            assertTrue(callsPrelude(out, "alive?"), out);
        });

        it("Task.start { block } emits through companion module", []() {
            auto out = emit(
                "# kex: no-check\n"
                "foul go do\n"
                "  Task.start { IO.printLine(\"async\") }\n"
                "end\n"
                "main do go() end\n");
            assertTrue(callsRemote(out, "call 'Kex.Task':'start'"), out);
        });

        it("emits source-owned Task.await receiver overloads", []() {
            const std::string source =
                "# kex: no-check\n"
                "make Task do\n"
                "  let await = Kex.Intrinsic.Process.await(this, :infinity)\n"
                "  let await(timeout) = Kex.Intrinsic.Process.await(this, timeout)\n"
                "end\n"
                "main do 0 end\n";
            auto out = emit(source);
            assertTrue(contains(out, "'await'/1 ="), out);
            assertTrue(contains(out, "'await'/2 ="), out);
        });

        it("task.await() routes through the source-owned receiver", []() {
            kex::ir::ExternalModules ext;
            ext.receiverFunctions["await"].push_back({"kex_prelude", "await", 1, {}});
            ext.receiverFunctions["await"].push_back({"kex_prelude", "await", 2, {"timeout"}});
            auto out = emitWithExternal(
                "# kex: no-check\n"
                "foul go do\n"
                "  let t = Task.start { 42 }\n"
                "  t.await()\n"
                "end\n"
                "main do go() end\n",
                ext);
            assertTrue(callsRemote(out, "call 'kex_prelude':'await'(T)"), out);
            assertTrue(!callsRemote(out, "call 'kex_task':'await'"), out);
        });

        it("Process.self without parens emits call through companion module", []() {
            kex::ir::ExternalModules ext;
            ext.nameToAtom["Process"] = "Kex.Process";
            ext.exportToBeamFn["Process.self"] = "self";
            ext.exportArity["Process.self"] = 0;
            auto out = emitWithExternal(
                "# kex: no-check\n"
                "foul go do\n"
                "  let me = Process.self\n"
                "  me\n"
                "end\n"
                "main do go() end\n",
                ext);
            assertTrue(callsRemote(out, "call 'Kex.Process':'self'("), out);
        });
    });

    describe("IR Core Erlang emitter — end-to-end compilation", []() {
        // These tests require erlc on PATH. Skip gracefully if not available.
        auto erlcAvailable = []() -> bool {
            return std::system("erlc -help > /dev/null 2>&1") == 0 ||
                   std::system("which erlc > /dev/null 2>&1") == 0;
        };

        it("hello world compiles and runs on BEAM", [&erlcAvailable]() {
            if (!erlcAvailable()) {
                return; // skip
            }
            // Emit .core (ctest runs from build dir, so runtime/beam is a valid relative path)
            auto out =
                emitProduction("main do\n  IO.printLine(\"hello from beam\")\nend\n", "e2e_hello");
            std::ofstream f("/tmp/kex_e2e_hello.core");
            f << out;
            f.close();
            int r2 = std::system(
                "erlc +from_core -pa runtime/beam -o /tmp /tmp/kex_e2e_hello.core "
                "> /dev/null 2>&1");
            assertEqual(r2, 0, "erlc should succeed");
            int r3 = std::system(
                "erl -noshell -pa runtime/beam -pa /tmp -eval "
                "'kex_e2e_hello:main(), halt()' > /dev/null 2>&1");
            assertEqual(r3, 0, "erl should exit 0");
        });

        it("function call compiles and produces correct output", [&erlcAvailable]() {
            if (!erlcAvailable()) {
                return;
            }
            const char* src = "let double(n: Integer) -> Integer = n * 2\n"
                              "main do\n"
                              "  IO.printLine(double(21))\n"
                              "end\n";
            auto out = emitProduction(src, "e2e_double");
            std::ofstream f("/tmp/kex_e2e_double.core");
            f << out;
            f.close();
            int r = std::system(
                "erlc +from_core -pa runtime/beam -o /tmp /tmp/kex_e2e_double.core "
                "> /dev/null 2>&1");
            assertEqual(r, 0, "erlc should succeed on double");
            FILE* pipe = popen(
                "erl -noshell -pa runtime/beam -pa /tmp -eval 'kex_e2e_double:main(), halt()'",
                "r");
            assertTrue(pipe != nullptr, "popen succeeded");
            char buf[256] = {};
            const char* line = fgets(buf, sizeof(buf), pipe);
            pclose(pipe);
            std::string actual(line ? line : "");
            while (!actual.empty() && (actual.back() == '\n' || actual.back() == '\r')) {
                actual.pop_back();
            }
            assertEqual(actual, std::string("42"), "double(21) should print 42");
        });

        it("preserves qualified uppercase constants on BEAM", [&erlcAvailable]() {
            if (!erlcAvailable()) {
                return;
            }
            auto out = emitProduction("main do IO.printLine(Math.PI) end\n", "e2e_math_pi");
            std::ofstream file("/tmp/kex_e2e_math_pi.core");
            file << out;
            file.close();
            int compileResult = std::system(
                "erlc +from_core -pa runtime/beam -o /tmp "
                "/tmp/kex_e2e_math_pi.core > /dev/null 2>&1");
            assertEqual(compileResult, 0, "erlc should compile Math.PI");
            FILE* pipe = popen(
                "erl -noshell -pa runtime/beam -pa /tmp "
                "-eval 'kex_e2e_math_pi:main(), halt()'",
                "r");
            assertTrue(pipe != nullptr, "popen succeeded");
            char buffer[256] = {};
            const char* line = fgets(buffer, sizeof(buffer), pipe);
            pclose(pipe);
            std::string actual(line ? line : "");
            while (!actual.empty() && (actual.back() == '\n' || actual.back() == '\r')) {
                actual.pop_back();
            }
            assertTrue(actual.rfind("3.14159", 0) == 0, "Math.PI must remain numeric on BEAM");
        });
    });

    // A literal `X.module.supports?(:f)` folds to what the BEAM runtime's
    // intrinsic table says (#856), read beside this test as the compiler
    // reads it beside itself.
    describe("IR lowering — module info folding", []() {
        it("folds a function reaching no probed intrinsic to true", []() {
            auto out = emit("main do\n  IO.printLine(Process.module.supports?(:register))\nend\n");
            assertTrue(
                !callsRemote(out, "'kex_intrinsic_module':'describe'"),
                "the folded call must not build the module info");
            assertTrue(
                !callsRemote(out, "'kex_intrinsic_module':'supports'"),
                "the folded call must not ask the runtime tables");
        });
        it("folds a whole module's supported? the same way", []() {
            auto out = emit("main do\n  IO.printLine(Math.module.supported?)\nend\n");
            assertTrue(
                !callsRemote(out, "'kex_intrinsic_module':'describe'"),
                "the folded field must not build the module info");
        });
        it("leaves a module info held as a value to the runtime tables", []() {
            auto out = emit(
                "main do\n  let info = Math.module\n  IO.printLine(info.supports?(:sqrt))\nend\n");
            assertTrue(callsRemote(out, "'kex_intrinsic_module':'describe'"), "the value is built");
            assertTrue(
                callsRemote(out, "'kex_intrinsic_module':'supports'"), "the runtime answers");
        });
    });

    describe("IR upgrade points — hot code reload", []() {
        it("makes a receiving function recurse through a remote call", []() {
            auto out = emitUpgradable(
                "foul serve(n: Integer) do\n"
                "  receive do\n"
                "    :inc => serve(n + 1)\n"
                "  end\n"
                "end\n",
                "srv");
            assertTrue(
                callsRemote(out, "call 'kex_srv':'serve'("),
                "the self-call after a receive must be remote");
            assertTrue(
                out.find("apply 'serve'/") == std::string::npos, "no local self-call may remain");
        });

        it("keeps local calls in a function that never receives", []() {
            auto out = emitUpgradable(
                "let count(n: Integer) -> Integer = n == 0 then 0 else count(n - 1)\n", "pure");
            assertTrue(
                contains(out, "apply 'count'/1("),
                "a function that does not receive keeps its local call");
            assertTrue(
                !callsRemote(out, "call 'kex_pure':'count'"),
                "no remote call is inserted without a receive");
        });

        it("lifts a receiving loop into an exported function", []() {
            auto out = emitUpgradable(
                "main do\n"
                "  var n = 0\n"
                "  loop do\n"
                "    receive do\n"
                "      :inc => n = n + 1\n"
                "      :stop => break\n"
                "    end\n"
                "  end\n"
                "  IO.printLine(n)\n"
                "end\n",
                "lifted");
            assertTrue(
                contains(out, "'__kex_loop_main_0'/1 ="), "the loop becomes a module function");
            assertTrue(contains(out, "'__kex_loop_main_0'/1, 'module_info'/0"), "and is exported");
            assertTrue(
                callsRemote(out, "call 'kex_lifted':'__kex_loop_main_0'("),
                "entered and continued through remote calls");
        });

        it("leaves a loop in place when an early return escapes it", []() {
            auto out = emitUpgradable(
                "foul firstBig() -> Integer do\n"
                "  loop do\n"
                "    receive do\n"
                "      n => return n if n > 10\n"
                "    end\n"
                "  end\n"
                "  0\n"
                "end\n",
                "early");
            assertTrue(
                out.find("__kex_loop_") == std::string::npos,
                "a `return` must stay in the function that catches it");
        });
    });

    describe("IR bool-conditions pass", []() {
        it("tests a block's comparison as itself once the block is in place", []() {
            const std::string source =
                "let keep(xs: [Integer], wanted: Integer -> Bool) -> [Integer] do\n"
                "  xs.reduce([]) { |all, x| wanted(x) then [...all, x] else all }\n"
                "end\n"
                "let big(xs: [Integer]) -> [Integer] = keep(xs) { |x| x > 2 }\n";
            const auto before = emitSpecialized(source, "bool_conditions_block", false);
            const auto after = emitSpecialized(source, "bool_conditions_block", true);
            assertTrue(
                occurrences(after, "'Kex.Unit'") < occurrences(before, "'Kex.Unit'"),
                "the specialized copy tests `x > 2` once: " + after);
        });

        it("keeps the test for a condition its IR does not prove a Bool", []() {
            const auto out = emitSpecialized(
                "let keep(xs: [Integer], wanted: Integer -> Bool) -> [Integer] do\n"
                "  xs.reduce([]) { |all, x| wanted(x) then [...all, x] else all }\n"
                "end\n",
                "bool_conditions_unknown", true);
            assertTrue(
                contains(bodyOf(out, "keep", 2), "'Kex.Unit'") || contains(out, "'Kex.Unit'"),
                "a block call's value is still tested for truthiness: " + out);
        });
    });

    describe("IR simplify pass", []() {
        it("inlines a small local function and computes the result", []() {
            auto out = emitSimplified(
                "let double(x: Integer) -> Integer = x * 2\n"
                "let answer -> Integer = double(21)\n",
                "simplify_local");
            const auto body = bodyOf(out, "answer");
            assertTrue(contains(body, "42"), "double(21) is 42 at compile time: " + body);
            assertTrue(!contains(body, "double"), "no call is left: " + body);
        });

        it("keeps a call whose inlined body could fail", []() {
            auto out = emitSimplified(
                "let ratio(x: Integer, y: Integer) -> Integer = x / y\n"
                "let answer(y: Integer) -> Integer = ratio(21, y)\n",
                "simplify_failing");
            assertTrue(
                contains(bodyOf(out, "answer", 1), "ratio"),
                "a division that can fail keeps the call, and its place");
        });

        it("copies a function over Erlang's state where it is called", []() {
            auto out = emitSimplified(
                "foul peek(cells: Any, at: Integer) -> Integer = BEAM.atomics.get(cells, at)\n"
                "foul stepped(cells: Any, at: Integer) -> Integer = peek(cells, at) + 1\n"
                "foul sum(cells: Any) -> Integer = stepped(cells, 1) + stepped(cells, 2)\n",
                "simplify_state");
            const auto body = bodyOf(out, "sum", 2);
            assertTrue(
                contains(body, "'atomics':'get'") && !contains(body, "'stepped'") &&
                    !contains(body, "'peek'"),
                "both reads are written in sum: " + body);
            // `atomics` raises an atom, which needs no place of the helper's.
            assertTrue(!contains(out, "__kexLocated"), out);
        });

        it("tests a modulo compared with zero as a remainder", []() {
            const auto out = emitSimplified(
                "let byThree?(n: Integer) -> Bool = n.modulo(3) == 0\n"
                "let notByThree?(n: Integer) -> Bool = n.modulo(-3) != 0\n"
                "let byN?(n: Integer, k: Integer) -> Bool = n.modulo(k) == 0\n"
                "let byZero?(n: Integer) -> Bool = n.modulo(0) == 0\n"
                "let shown(n: Integer) -> Integer = n.modulo(3)\n",
                "simplify_modulo_zero");
            for (const auto* name : {"byThree?", "notByThree?"}) {
                const auto body = bodyOf(out, name, 1);
                assertTrue(
                    contains(body, "'rem'") && !contains(body, "modulo"),
                    std::string(name) + " is one rem: " + body);
            }
            // A divisor that may be zero keeps the call that reports it, and
            // a modulo whose value is used keeps its floored result.
            assertTrue(!contains(bodyOf(out, "byN?", 2), "'rem'"), bodyOf(out, "byN?", 2));
            assertTrue(!contains(bodyOf(out, "byZero?", 1), "'rem'"), bodyOf(out, "byZero?", 1));
            assertTrue(!contains(bodyOf(out, "shown", 1), "'rem'"), bodyOf(out, "shown", 1));
        });

        it("writes bit operations at literal positions as Erlang's own", []() {
            const auto out = emitSimplified(
                "let field(n: Integer) -> Integer =\n"
                "  Kex.Intrinsic.Bits.and(Kex.Intrinsic.Bits.shiftRight(n, 3), 7)\n"
                "let flag?(n: Integer) -> Bool = Kex.Intrinsic.Bits.test?(n, 4)\n"
                "let far(n: Integer, by: Integer) -> Integer =\n"
                "  Kex.Intrinsic.Bits.shiftLeft(n, by)\n"
                "let wrong(n: Integer) -> Integer = Kex.Intrinsic.Bits.shiftLeft(n, -1)\n"
                "let mask -> Integer = field(0xFF)\n",
                "simplify_bits");
            const auto field = bodyOf(out, "field", 1);
            assertTrue(
                contains(field, "'bsr'") && !contains(field, "kex_intrinsic_bits"),
                "a literal distance is a plain shift: " + field);
            const auto flag = bodyOf(out, "flag?", 1);
            assertTrue(
                contains(flag, "'band'") && contains(flag, "16"), "one test of a mask: " + flag);
            // Any other distance keeps the check that it is not negative.
            for (const auto& [name, arity] : {std::pair{"far", 2}, std::pair{"wrong", 1}}) {
                const auto body = bodyOf(out, name, arity);
                assertTrue(!contains(body, "'bsl'"), std::string(name) + ": " + body);
            }
        });

        it("reads a module's own constant as its value", []() {
            const auto out = emitSimplified(
                "module Ports do\n"
                "  let WIDTH = 8\n"
                "  let NEXT = WIDTH * 2 + 1\n"
                "  let own(n: Integer) -> Integer = n + WIDTH + NEXT\n"
                "end\n"
                "let outside -> Integer = Ports.NEXT\n",
                "simplify_constants");
            assertTrue(contains(out, "17"), "NEXT is worked out: " + out);
            assertTrue(!contains(out, "persistent_term"), "a literal is not kept: " + out);
        });

        it("decides a match on a literal", []() {
            auto out = emitSimplified(
                "let pick(n: Integer) -> String = match n do\n"
                "  0 => \"zero\"\n"
                "  _ => \"other\"\n"
                "end\n"
                "let answer -> String = pick(0)\n",
                "simplify_match");
            const auto body = bodyOf(out, "answer");
            assertTrue(
                !contains(body, "pick") && !contains(body, "case"), "one arm is left: " + body);
        });

#ifdef KEX_RUNTIME_BEAM_DIR
        it("inlines the standard library: 30.second.wholeMilliseconds is 30000", []() {
            const auto body = bodyOf(
                simplifiedWithPrelude(
                    "let waitMs -> Integer = 30.second.wholeMilliseconds\n", "simplify_stdlib"),
                "waitMs");
            assertTrue(contains(body, "30000"), "the span is folded: " + body);
            assertTrue(
                !contains(body, "call") && !contains(body, "apply"), "no call is left: " + body);
        });

        it("decides a receiver test the checker proved: api.within(30.second)", []() {
            const auto out = simplifiedWithPrelude(
                "record Counter do\n"
                "  count : Integer = 0\n"
                "end\n"
                "serving Counter do\n"
                "  slot get -> Integer = @count\n"
                "end\n"
                "let patient(api: Server<Counter>) -> Server<Counter> = api.within(30.second)\n",
                "simplify_within");
            const auto body = bodyOf(out, "patient", 1);
            assertTrue(contains(body, "30000"), "the timeout is folded: " + body);
            assertTrue(!contains(body, "within"), "no call of within is left: " + body);
        });

        it("inlines even? and n.modulo(k) by a literal as rem arithmetic", []() {
            const auto core = simplifiedWithPrelude(
                "let pair?(n: Integer) -> Bool = n.even?\n"
                "let lastDigit(n: Integer) -> Integer = n.modulo(10)\n"
                "let byZero(n: Integer) -> Integer = n.modulo(0)\n",
                "simplify_modulo");
            for (const auto* name : {"pair?", "lastDigit"}) {
                const auto body = bodyOf(core, name, 1);
                assertTrue(
                    contains(body, "'rem'"), std::string(name) + " is rem arithmetic: " + body);
                assertTrue(
                    !contains(body, "kex_prelude") && !contains(body, "kex_intrinsic_integer"),
                    std::string(name) + " calls nothing: " + body);
            }
            assertTrue(
                !contains(bodyOf(core, "byZero", 1), "'rem'"),
                "a zero divisor keeps the call that reports it: " + bodyOf(core, "byZero", 1));
        });

        it("flips a list's front with one reverse onto the rest", []() {
            const auto core = simplifiedWithPrelude(
                "let flip(xs: [Integer], k: Integer) -> [Integer] =\n"
                "  [...xs.take(k).reverse, ...xs.drop(k)]\n",
                "simplify_flip");
            const auto body = bodyOf(core, "flip", 2);
            // take and drop call the list's own walk, not the prelude's
            // dispatch, and the reversed front goes onto the rest.
            assertTrue(callsRemote(core, "call 'kex_intrinsic_list':'take'(Xs, K)"), core);
            assertTrue(callsRemote(core, "call 'kex_intrinsic_list':'drop'(Xs, K)"), core);
            assertTrue(
                contains(core, "call 'lists':'reverse'(") && !contains(body, "'append'"), core);
            assertTrue(!contains(core, "'kex_prelude'"), core);
        });

        it("inlines the runtime's small Erlang functions as their abstract code says", []() {
            const auto core = simplifiedWithPrelude(
                "let size(n: Integer) -> Integer = n.abs\n"
                "let total(xs: [Integer]) -> Integer = xs.count\n"
                "let head(xs: [Integer]) -> Integer? = xs.first\n",
                "simplify_intrinsics");
            // kex_intrinsic_number:abs/1 is erlang:abs/1, and
            // kex_intrinsic_list:length/1 erlang:length/1: called directly.
            assertTrue(callsRemote(core, "call 'erlang':'abs'(N)"), core);
            assertTrue(callsRemote(core, "call 'erlang':'length'(Xs)"), core);
            // first/1's two clauses are a case on the list.
            const auto head = bodyOf(core, "head", 1);
            assertTrue(contains(head, "case Xs of") && contains(head, "'None'"), head);
            assertTrue(!contains(core, "'kex_intrinsic_"), core);
        });

        it("writes operators as operations, with what the operands are", []() {
            using kex::ir::Op;
            using kex::ir::Operands;
            const auto only = [](const std::string& source, const std::string& stem) {
                auto found = operationsOf(source, "f", stem);
                assertEqual(found.size(), std::size_t{1});
                return std::move(found.at(0));
            };
            const auto integers = only("let f(a: Integer, b: Integer) = a * b\n", "op_integers");
            assertTrue(integers.op == Op::Mul && integers.operands == Operands::Integer);
            const auto floats = only("let f(a: Float, b: Float) = a * b\n", "op_floats");
            assertTrue(floats.op == Op::Mul && floats.operands == Operands::Float);
            const auto numbers = only("let f(a: Float, b: Integer) = a * b\n", "op_mixed");
            assertTrue(numbers.op == Op::Mul && numbers.operands == Operands::Unknown);
            const auto less = only("let f(a: Float, b: Float) = a < b\n", "op_less");
            assertTrue(less.op == Op::Lt && less.operands == Operands::Float);
            const auto equal = only("let f(a: String, b: String) = a == b\n", "op_equal");
            assertTrue(equal.op == Op::Eq && equal.operands == Operands::Unknown);
            const auto negated = only("let f(a: Float) = -a\n", "op_negated");
            assertTrue(negated.op == Op::Neg && negated.operands == Operands::Float);
        });

        it("writes a BEAM.erlang operator as raw arithmetic", []() {
            const auto found = operationsOf(
                "foul f(a: Integer, b: Integer) -> Integer = BEAM.erlang.rem(a, b)\n", "f",
                "op_foreign");
            assertEqual(found.size(), std::size_t{1});
            assertTrue(found[0].op == kex::ir::Op::Mod && found[0].raw);
        });

        it("imports Erlang's operators as operations, and keeps them in a table", []() {
            // Each function as imported, and again as a table gives it back.
            std::size_t operations = 0;
            const std::function<void(const kex::ir::Expr&)> check = [&](const kex::ir::Expr& e) {
                const auto problem = kex::ir::operationProblem(e);
                assertTrue(!problem, problem.value_or(""));
                operations += std::holds_alternative<kex::ir::Intrinsic>(e.node);
                kex::ir::forEachChild(e, [&](const kex::ir::ExprPtr& c) {
                    if (c) {
                        check(*c);
                    }
                });
            };
            namespace runtime = kex::ir::runtime;
            for (const auto& module : {runtime::kNumber, runtime::kInteger, runtime::kList}) {
                const auto imported = kex::ir::importRuntimeFunctions(KEX_RUNTIME_BEAM_DIR, module);
                kex::ir::FunctionTable table(kex::ir::encodeFunctionTable(imported));
                for (const auto& fn : imported) {
                    for (const auto* each : {&fn, table.find(fn.name, fn.arity)}) {
                        assertTrue(each != nullptr, fn.name);
                        for (const auto& clause : each->clauses) {
                            check(*clause.body);
                            if (clause.guard && *clause.guard) {
                                check(**clause.guard);
                            }
                        }
                    }
                }
            }
            assertTrue(operations > 0, "the runtime's functions hold operators");
        });

        it("keeps every part of an operation in a table", []() {
            using namespace kex::ir;
            FunDef fn;
            fn.name = "f";
            FunClause clause;
            Intrinsic in{Op::Quot, {}, "a.kex:1:2: ", Operands::Integer, true, "b.kex:3:4"};
            in.args.push_back(lit(LitKind::Int, "7"));
            in.args.push_back(lit(LitKind::Int, "2"));
            clause.body = std::make_unique<Expr>();
            clause.body->node = std::move(in);
            fn.clauses.push_back(std::move(clause));
            std::vector<FunDef> functions;
            functions.push_back(std::move(fn));
            FunctionTable table(encodeFunctionTable(functions));
            const auto& read = std::get<Intrinsic>(table.find("f", 0)->clauses.at(0).body->node);
            assertTrue(read.op == Op::Quot && read.operands == Operands::Integer && read.raw);
            assertEqual(read.overflowSite, std::string("a.kex:1:2: "));
            assertEqual(read.faultSite, std::string("b.kex:3:4"));
            assertEqual(read.args.size(), std::size_t{2});
        });

        it("refuses an operation that cannot be one", []() {
            using namespace kex::ir;
            const auto problem = [](auto node) {
                Expr e;
                e.node = std::move(node);
                return operationProblem(e).value_or("");
            };
            const auto args = [](const char* left, const char* right) {
                std::vector<ExprPtr> out;
                out.push_back(lit(LitKind::Int, left));
                out.push_back(lit(LitKind::Int, right));
                return out;
            };
            assertEqual(
                problem(Call{"erlang", "div", 2, args("7", "2")}),
                std::string("calls erlang:div, which has a name of its own"));
            assertEqual(
                problem(Intrinsic{Op::Neg, args("7", "2")}),
                std::string("has an operation on 2 operand(s) instead of 1"));
            assertEqual(problem(Intrinsic{Op::Add, args("7", "2")}), std::string());
            assertEqual(
                problem(Call{"erlang", "band", 2, args("7", "2")}),
                std::string("calls erlang:band, which has a name of its own"));
            assertEqual(
                problem(Call{primitives::kModule, primitives::kBitAnd, 2, args("7", "2")}),
                std::string());
            assertEqual(problem(Call{"erlang", "max", 2, args("7", "2")}), std::string());
            assertEqual(
                problem(Call{"erlang", "is_function", 2, args("7", "2")}),
                std::string("calls erlang:is_function, which has a name of its own"));
            assertEqual(
                problem(Call{"erlang", "element", 2, args("7", "2")}),
                std::string("calls erlang:element, which has a name of its own"));
            // Not at a position written out: Erlang's own to decide.
            assertEqual(problem(Call{"erlang", "element", 2, args("0", "2")}), std::string());
        });

        const std::string typed = R"KEX(type Shape = Circle(Integer) | Empty

type Either = Shape | Integer

type Color = Red | Green

record Point do
  x : Float
  tag : String
end

half : Integer -> Integer
let half(0) = 0
let half(n) = n / 2

let area(s: Shape, scale: Float) -> Float = scale * 2.0
let across(p: Point) -> Float = p.x
let either(e: Either) -> Integer = 1
let color(c: Color) -> Color = c
let untyped(v) = v
let named(xs: [Integer], a: A) -> String = "x"
let maybe(n: Integer) -> Integer? do
  return None if n < 0

  Just(n)
end
let count(n: Integer, step: Integer = 1) -> Integer = n + step
)KEX";

        it("puts what the checker proved on functions and fields", [typed]() {
            const auto module = lowerSource(typed);
            const auto types = [&](const std::string& name) {
                return typesOf(functionOf(module.functions, name));
            };
            assertEqual(types("half"), std::string("Integer -> Integer\nInteger -> Integer"));
            assertEqual(types("area"), std::string("variant Shape, Float -> Float"));
            assertEqual(types("across"), std::string("record Point -> Float"));
            assertEqual(types("color"), std::string("variant Color -> variant Color"));
            // A union has no values but those of its types.
            assertEqual(types("either"), std::string("Any -> Integer"));
            assertEqual(types("untyped"), std::string("Any -> Any"));
            assertEqual(types("named"), std::string("List, Any -> String"));
            assertEqual(types("maybe"), std::string("Integer -> variant Optional"));
            // One left out arrives as something else.
            assertEqual(types("count"), std::string("Integer, Any -> Integer"));
            const auto& body = *functionOf(module.functions, "across").clauses.at(0).body;
            const auto* read = std::get_if<kex::ir::FieldGet>(&body.node);
            assertTrue(read != nullptr, "a field read");
            assertEqual(shown(read->type), std::string("Float"));
        });

        it("types nothing in a program whose check failed", [typed]() {
            const auto module = lowerSource(typed, {.checked = false});
            for (const auto& function : module.functions) {
                for (const auto& clause : function.clauses) {
                    assertEqual(shown(clause.result), std::string("Any"), function.name);
                    for (const auto& param : clause.params) {
                        assertEqual(shown(param->proven.type), std::string("Any"), function.name);
                    }
                }
            }
        });

        it("writes out where a value goes between a type and Any, once", []() {
            auto module = lowerSource(R"KEX(record Point do
  x : Float
end

let same(v) = v
let across(p: Point) -> Float = p.x
let passed(n: Integer) -> Integer = same(n)
let kept(n: Integer) -> Integer = kept(n + 1)
let first(xs: [Integer]) -> Integer do
  match xs do
    [x | _] => x + 1
    _ => 0
  end
end
)KEX");
            assertTrue(kex::backend::convertTypes(module.functions) > 0);
            const auto conversions = [&](const std::string& name) {
                return conversionsIn(*functionOf(module.functions, name).clauses.at(0).body);
            };
            assertEqual(conversions("same"), std::string());
            // A field is kept as Any, in a record that is.
            assertEqual(conversions("across"), std::string("[Any > Float][record Point > Any]"));
            assertEqual(conversions("passed"), std::string("[Any > Integer][Integer > Any]"));
            assertEqual(conversions("kept"), std::string());
            assertEqual(conversions("first"), std::string("[Any > Integer]"));
            assertEqual(kex::backend::convertTypes(module.functions), std::size_t{0});
            assertTrue(kex::ir::verify(module).empty(), "it still verifies");
        });

        it("negates a Float where -3 is one", []() {
            const auto found = operationsOf("let below() -> Float = -3\n", "below", "op_negated");
            assertEqual(found.size(), std::size_t{1});
            assertTrue(found[0].operands == kex::ir::Operands::Float);
        });

        // The library's names too are typed there, as far as these files read
        // them: a type said wrong is two that do not agree.
        it("finds no value of two types in the examples", []() {
            namespace fs = std::filesystem;
            const char* folder = std::getenv("KEX_TYPES_OF");
            std::size_t converted = 0;
            std::string wrong;
            for (const auto& entry :
                 fs::recursive_directory_iterator(folder ? folder : KEX_EXAMPLES_DIR)) {
                if (entry.path().extension() != ".kex") {
                    continue;
                }
                std::ifstream file(entry.path());
                const std::string source{std::istreambuf_iterator<char>(file), {}};
                try {
                    kex::Lexer lexer(source);
                    kex::Parser parser(lexer.tokenizeAll());
                    const auto program = parser.parseProgram();
                    kex::semantic::Analyzer analyzer(&testInterfaces());
                    if (!analyzer.analyze(program)) {
                        continue; // reads another file, or shows an error
                    }
                    for (auto& module : lowerModulesChecked(program, "types")) {
                        kex::ir::expandClauseTests(module);
                        for (const auto& problem : kex::ir::verify(module)) {
                            if (problem.find("type") != std::string::npos) {
                                wrong += "\n" + entry.path().string() + ": " + problem;
                            }
                        }
                        kex::backend::convertTypes(module.functions);
                        if (kex::backend::convertTypes(module.functions) != 0) {
                            wrong += "\n" + entry.path().string() + ": converted twice";
                        }
                        ++converted;
                    }
                } catch (const std::logic_error& error) {
                    wrong += "\n" + entry.path().string() + ": " + error.what();
                } catch (const std::exception&) {
                    continue; // not a program lowering takes
                }
            }
            assertTrue(wrong.empty(), wrong);
            assertTrue(converted > 50, std::to_string(converted) + " modules");
        });

        it("emits nothing on BEAM for a type or a conversion", []() {
            using namespace kex::ir;
            const std::string source = "let twice(n: Integer) -> Integer = n * 2\n"
                                       "let passed(v, n: Integer) -> Integer = twice(n)\n";
            auto converted = lowerSource(source);
            kex::backend::convertTypes(converted.functions);
            for (auto& function : converted.functions) {
                for (auto& clause : function.clauses) {
                    auto whole = std::make_unique<Expr>();
                    whole->node =
                        Convert{std::move(clause.body), Type{Type::Kind::Integer, {}}, Type{}};
                    clause.body = std::move(whole);
                }
            }
            assertEqual(
                emitted(std::move(converted)).source,
                emitted(lowerSource(source, {.checked = false})).source);
        });

        it("keeps types in a table", [typed]() {
            const auto module = lowerSource(typed);
            kex::ir::FunctionTable table(kex::ir::encodeFunctionTable(module.functions));
            for (const auto& function : module.functions) {
                const auto* read = table.find(function.name, function.arity);
                assertTrue(read != nullptr, function.name);
                assertEqual(typesOf(*read), typesOf(function), function.name);
            }
            const auto& body = *table.find("across", 1)->clauses.at(0).body;
            assertEqual(shown(std::get<kex::ir::FieldGet>(body.node).type), std::string("Float"));
        });

        it("refuses types that do not agree", []() {
            using namespace kex::ir;
            using Kind = Type::Kind;
            const auto problem = [](auto node) {
                Expr e;
                e.node = std::move(node);
                return typeProblem(e).value_or("");
            };
            const auto bound = [](Type type) {
                Proven proven;
                proven.type = std::move(type);
                return Let{"n", lit(LitKind::Int, "1"), var("n"), proven};
            };
            assertEqual(problem(bound({Kind::Integer, {}})), std::string());
            assertEqual(problem(bound({})), std::string());
            assertEqual(
                problem(bound({Kind::Float, {}})),
                std::string("binds `n` to a value of another type"));
            assertEqual(
                problem(bound({Kind::Record, {}})),
                std::string("has a type without a name, or a name without its type"));
            assertEqual(
                problem(Convert{var("n"), Type{Kind::Float, {}}, Type{Kind::Integer, {}}}),
                std::string("converts a value neither to Any nor from it"));
            assertEqual(problem(Convert{var("n"), Type{Kind::Float, {}}, Type{}}), std::string());
            FunClause clause;
            clause.body = lit(LitKind::String, "a");
            clause.result = {Kind::Integer, {}};
            assertEqual(
                typeProblem(clause).value_or(""),
                std::string("returns a value of another type than its result"));
        });

        it("says a type test and a field read of Erlang's as its own", []() {
            using namespace kex::ir;
            const auto said = [](const std::string& name, std::vector<const char*> numbers) {
                std::vector<ExprPtr> args;
                for (const auto* number : numbers) {
                    args.push_back(lit(LitKind::Int, number));
                }
                return erlangCall("erlang", name, std::move(args));
            };
            const auto op = [](const ExprPtr& e) {
                const auto* in = std::get_if<Intrinsic>(&e->node);
                return in ? std::optional(in->op) : std::nullopt;
            };
            assertTrue(op(said("is_binary", {"1"})) == Op::IsString);
            assertTrue(op(said("is_function", {"1"})) == Op::IsFunction);
            assertTrue(op(said("is_function", {"1", "2"})) == Op::TakesArguments);
            assertTrue(op(said("is_record", {"1", "2", "3"})) == Op::IsTagged);
            assertTrue(op(said("tuple_size", {"1"})) == Op::TupleSize);
            const auto read = said("element", {"3", "1"});
            const auto* field = std::get_if<FieldGet>(&read->node);
            assertTrue(field && field->position == 3, "element(3, _) reads a field");
            assertTrue(
                std::holds_alternative<Call>(said("element", {"0", "1"})->node),
                "no field is at 0");
        });

        it("says Erlang's functions as primitives, and those as Erlang's again", []() {
            using namespace kex::ir;
            const auto roundTrip = [](const std::string& module, const std::string& name,
                                      std::size_t arity) {
                std::vector<ExprPtr> args;
                for (std::size_t i = 0; i < arity; ++i) {
                    args.push_back(lit(LitKind::Int, "1"));
                }
                const auto said = erlangCall(module, name, std::move(args));
                const auto& call = std::get<Call>(said->node);
                const auto [erlangModule, erlangName] = erlangFunction(call);
                return call.module + " " + call.name + " " + erlangModule + ":" + erlangName;
            };
            assertEqual(roundTrip("maps", "get", 2), std::string("Kex.Primitive.Map get maps:get"));
            assertEqual(
                roundTrip("maps", "get", 3), std::string("Kex.Primitive.Map getOr maps:get"));
            assertEqual(
                roundTrip("lists", "reverse", 2),
                std::string("Kex.Primitive.List reverseOnto lists:reverse"));
            assertEqual(
                roundTrip("erlang", "error", 1), std::string("Kex.Primitive fail erlang:error"));
            assertEqual(
                roundTrip("kex_intrinsic_map", "get", 2),
                std::string("Kex.Intrinsic.map get kex_intrinsic_map:get"));
            assertEqual(
                roundTrip("kex_io", "inspect_plain", 1),
                std::string("Kex.Runtime.values inspect_plain kex_io:inspect_plain"));
            // What has no neutral name keeps Erlang's.
            assertEqual(
                roundTrip("lists", "reverse", 1), std::string("lists reverse lists:reverse"));
        });

        it("imports a runtime function's guards that cannot raise", []() {
            // show(Value) when is_integer(Value) -> ...; show(Value) when
            // is_binary(Value) -> ...; show(Value) -> ...
            const auto imported =
                kex::ir::importRuntimeFunctions(KEX_RUNTIME_BEAM_DIR, kex::ir::runtime::kKex);
            const auto show = std::find_if(imported.begin(), imported.end(), [](const auto& fn) {
                return fn.name == "show" && fn.arity == 1;
            });
            assertTrue(show != imported.end(), "kex_intrinsic_kex:show/1 is imported");
            assertEqual(show->clauses.size(), std::size_t{3});
            const auto& guard = show->clauses[0].guard;
            assertTrue(guard.has_value() && *guard, "its first clause keeps its guard");
            const auto* test = std::get_if<kex::ir::Intrinsic>(&(*guard)->node);
            assertTrue(
                test && test->op == kex::ir::Op::IsInteger && test->args.size() == 1 &&
                    std::holds_alternative<kex::ir::Var>(test->args[0]->node),
                "the guard asks whether the clause's variable is an Integer");
            assertTrue(!show->clauses[2].guard, "its last clause has none");
        });

        it("forwards to a runtime function whose clauses are too many to copy", []() {
            // `"${c}"` is showValue/Showable, `kex_intrinsic_kex:show(this)`.
            // show's guarded clauses, inlined inside it, made it too big to
            // take, and the call stayed on the prelude's. A Char is a tagged
            // tuple: no type test answers for it.
            const auto core = simplifiedWithPrelude(
                "let label(c: Char) -> String = \"<${c}>\"\n", "simplify_forward_guarded");
            const auto body = bodyOf(core, "label", 1);
            assertTrue(callsRemote(body, "call 'kex_intrinsic_kex':'show'(C)"), body);
            assertTrue(!contains(body, "'kex_prelude'"), body);
        });

        it("answers an inlined type test where the checker proved the type", []() {
            // show(Value) when is_integer(Value) -> integer_to_binary(Value):
            // `n` is an Integer, so the first clause is the one taken.
            const auto core = simplifiedWithPrelude(
                "let label(n: Integer) -> String = \"${n}\"\n"
                "let flag(b: Bool) -> String = \"${b}\"\n",
                "simplify_type_facts");
            const auto label = bodyOf(core, "label", 1);
            assertTrue(callsRemote(label, "call 'erlang':'integer_to_binary'(N)"), label);
            assertTrue(!contains(label, "'kex_intrinsic_kex'"), label);
            assertTrue(!contains(label, "is_integer"), label);
            // A Bool is neither an integer nor a binary: the last clause.
            const auto flag = bodyOf(core, "flag", 1);
            assertTrue(!contains(flag, "integer_to_binary") && !contains(flag, "is_binary"), flag);
        });

        it("trusts no type in a function whose parameter has none written", []() {
            // `bumped(1.5)` adds to a Float. The checker types `w` an Integer
            // for the literal `1`, which held for one call only:
            // integer_to_binary of 2.5 was a badarg.
            const auto core = simplifiedWithPrelude(
                "let bumped(v) do\n  let w = v + 1\n  \"${w}\"\nend\n",
                "simplify_untyped_parameter");
            const auto body = bodyOf(core, "bumped", 1);
            assertTrue(!contains(body, "integer_to_binary"), body);
        });

        it("knows a block's parameters in the copy it is written into", []() {
            // `apply(n + 1)` passes a computed value, and the copy of `both`
            // with the block in place cloned the block's `"${x}"`: what the
            // checker proved of `x` must reach the copy.
            const auto core = simplifiedWithPrelude(
                "let both(a: Integer, apply: Integer -> String) -> String = apply(a) + apply(a + "
                "1)\n"
                "let label(n: Integer) -> String = both(n) { |x| \"<${x}>\" }\n",
                "simplify_block_facts", true);
            assertTrue(occurrences(core, "call 'erlang':'integer_to_binary'(") >= 2, core);
            assertTrue(!contains(core, "'kex_intrinsic_kex':'show'"), core);
        });

        it("applies a block it can see in place of a closure call", []() {
            // `f(n)`, `f` bound to a block: the block's body with `x` bound to
            // `n`, and no closure made at all.
            const auto core = simplifiedWithPrelude(
                "let twice(n: Integer) -> Integer do\n"
                "  let f = { |x| x * 2 }\n"
                "  f(n) + f(n + 1)\n"
                "end\n",
                "simplify_applied_block");
            const auto body = bodyOf(core, "twice", 1);
            assertTrue(occurrences(body, "fun (") == 1, body); // twice's own
            assertTrue(!contains(body, "apply "), body);
            assertTrue(occurrences(body, "call 'erlang':'*'(") >= 2, body);
        });

        it("copies a function for each block when one caller passes two", []() {
            // `twice` passes `rows` a different block each call: each call
            // goes to its own copy, though `rows` hands its block on to a
            // copy of its own made first.
            const auto core = simplifiedWithPrelude(
                "let rows(u: [Float], matrix: Integer -> Integer -> Float) -> [Float] do\n"
                "  (0..u.count - 1).map do |i|\n"
                "    let (_, total) = u.reduce((0, 0.0)) { |(j, sum), x| (j + 1, sum + matrix(i, "
                "j) * x) }\n"
                "    total\n"
                "  end\n"
                "end\n"
                "let twice(u: [Float]) -> [Float] do\n"
                "  let product = rows(u) { |i, j| 1.0 / (i + j + 1) }\n"
                "  rows(product) { |i, j| 1.0 / (i * j + 1) }\n"
                "end\n",
                "specialize_two_blocks", true);
            const auto body = bodyOf(core, "twice", 1);
            assertTrue(!contains(body, "apply 'rows'/2"), body);
            assertTrue(occurrences(body, "apply 'rows__block") == 2, body);
        });

        it("leaves a block that returns early a closure call", []() {
            // A `return` in the block leaves the function the block is
            // written in, which the emitter catches per function: written in
            // place, it would leave `firstOver` instead.
            const auto core = simplifiedWithPrelude(
                "let firstOver(xs: [Integer]) -> Integer do\n"
                "  let f = { |x| return x if x > 1; 0 }\n"
                "  f(1) + xs.count\n"
                "end\n",
                "simplify_block_returns");
            const auto body = bodyOf(core, "firstOver", 1);
            assertTrue(contains(body, "apply "), body);
        });

        it("writes an Optional's or in place, its argument test answered", []() {
            // `o.or(0)` reaches `or/Optional`, which picks `or/Optional,X` by
            // its argument: 0 is no block, and the copy is the match on
            // `Just`/`None`, which takes every Optional.
            const auto core = simplifiedWithPrelude(
                "let pick(o: Integer?) -> Integer = o.or(0)\n", "simplify_optional_or", true);
            const auto body = bodyOf(core, "pick", 1);
            assertTrue(!contains(body, "kex_prelude"), body);
            assertTrue(contains(body, "{'Just', "), body);
        });

        it("calls an Optional's own into for an Optional receiver", []() {
            const auto core = simplifiedWithPrelude(
                "let next(o: Integer?) -> Integer? = o.into { |n| n > 0 then Just(n - 1) else None "
                "}\n",
                "simplify_optional_into", true);
            const auto body = bodyOf(core, "next", 1);
            assertTrue(!contains(body, "'kex_prelude':'into'("), body);
        });

        it("puts a String into an interpolation as it is", []() {
            // A String's showValue is itself: its UTF-8 was checked where it
            // was read, and Showable's default checked it again.
            const auto core = simplifiedWithPrelude(
                "let label(s: String) -> String = \"<${s}>\"\n", "simplify_string_hole");
            const auto body = bodyOf(core, "label", 1);
            assertTrue(contains(body, "#<S>('all'"), body);
            assertTrue(!contains(body, "call '"), body);
        });

        it("takes [] and [_|_] as every list, true and false as every Bool", []() {
            const auto core = simplifiedWithPrelude(
                "let none?(xs: [Integer]) -> Bool = xs.empty?\n", "simplify_cover");
            const auto body = bodyOf(core, "none?", 1);
            assertTrue(contains(body, "case Xs of") && !contains(body, "'kex_prelude'"), body);
        });

        it("calls a number's own function where the checker proved its type", []() {
            const auto core = simplifiedWithPrelude(
                "let none?(x: Float) -> Bool = x.zero?\n"
                "let larger(a: Integer, b: Integer) -> Integer = a.max(b)\n"
                "let smaller(a: Integer, b: Integer) -> Integer = a.min(b)\n"
                "let bounded(a: Float) -> Float = a.clamp(0.0, 1.0)\n"
                "let atLeast(a: String, b: String) -> Bool = a >= b\n",
                "simplify_numbers");
            // Float's zero?, not the dispatcher every zero? shares.
            assertTrue(!contains(bodyOf(core, "none?", 1), "'zero?'"), core);
            // Comparable's defaults as make Number got them, `compare` on a
            // Number in place, and put in place: one comparison each.
            const auto larger = bodyOf(core, "larger", 2);
            assertTrue(contains(larger, "call 'erlang':'<'(A, B)"), larger);
            assertTrue(!contains(larger, "'>'") && !contains(larger, "'Less'"), larger);
            const auto smaller = bodyOf(core, "smaller", 2);
            assertTrue(contains(smaller, "call 'erlang':'>'(A, B)"), smaller);
            assertTrue(!contains(smaller, "'<'"), smaller);
            const auto bounded = bodyOf(core, "bounded", 1);
            assertTrue(!contains(bounded, "'kex_prelude'"), bounded);
            // String's `>=`, Comparable's default: compare's answer is not
            // built only to be tested.
            const auto atLeast = bodyOf(core, "atLeast", 2);
            assertTrue(contains(atLeast, "'>='") && !contains(atLeast, "'Less'"), atLeast);
        });
#endif
    });

    describe("IR Core Erlang emitter — fault sites", []() {
        // A library call whose result is used carries its site as its line,
        // read off the stack trace when it faults; one that may be a tail
        // call leaves no frame, so it keeps its located helper's try.
        // Tests run after this block returns, so each emits its own.
        const auto emitted = []() {
            return emit(
                "let rootPlus(x: Float) -> Float = Math.sqrt(x) + 1.0\n"
                "let root(x: Float) -> Float = Math.sqrt(x)\n"
                "main do\n  IO.printLine(rootPlus(4.0) + root(9.0))\nend\n");
        };
        const auto body = [](const std::string& out, const std::string& name) {
            // Its definition, `'name'/N =`, not a call of it.
            auto at = out.find("'" + name + "'/");
            while (at != std::string::npos &&
                   out.compare(
                       out.find_first_not_of("0123456789", at + name.size() + 3), 2, " =") != 0) {
                at = out.find("'" + name + "'/", at + 1);
            }
            return at == std::string::npos ? std::string()
                                           : out.substr(at, out.find("\n'", at + 1) - at);
        };
        it("gives a used call a site line and no try", [=]() {
            const auto plus = body(emitted(), "rootPlus");
            assertTrue(contains(plus, "-| [") && contains(plus, "{'file', \"<stdin>\"}"), plus);
            assertTrue(!contains(plus, "__kexLocated") && !contains(plus, "'located'"), plus);
        });
        it("keeps the try on a call in tail position", [=]() {
            const auto tail = body(emitted(), "root");
            assertTrue(contains(tail, "apply '__kexLocated") && !contains(tail, "-| ["), tail);
        });
        it("leaves a function value called last a tail call", [=]() {
            const auto out = emit(
                "let applied(f: Float -> Float, x: Float) -> Float = f(x)\n"
                "main do\n  IO.printLine(applied(~Math.sqrt, 4.0))\nend\n");
            const auto tail = body(out, "applied");
            assertTrue(!tail.empty() && !contains(tail, "try") && contains(tail, "-| ["), tail);
        });
        it("gives the calls inside a spread site lines", [=]() {
            const auto out = emit(
                "let flip(xs: [Integer], k: Integer) -> [Integer] =\n"
                "  [...xs.take(k).reverse, ...xs.drop(k)]\n"
                "main do\n  IO.printLine(flip([1, 2, 3], 2))\nend\n");
            assertTrue(!contains(body(out, "flip"), "__kexLocated"), body(out, "flip"));
        });
        it("exports the module's sites in line order", [=]() {
            const auto out = emitted();
            assertTrue(contains(out, "'__kexSites'/0"), out);
            assertTrue(contains(out, "{\"<stdin>:1:"), out);
        });
    });

    return runAll();
}
