#include "test.hxx"
#include "../src/lexer/lexer.hxx"
#include "../src/parser/parser.hxx"
#include "../src/interpreter/evaluator.hxx"
#include "../src/interpreter/fiber.hxx"
#include "../src/common/runtime_dir.hxx"
#include "../src/driver/dependencies.hxx"
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <sstream>

using namespace kex;
using namespace kex::interpreter;
using namespace test;

// Runs `source` as the walker runs a program: the modules it uses merged in,
// expanded and checked first (kex::driver::prepareForWalker), the evaluator
// reading the checked answers.
auto runChecked(
    const std::string& source, Evaluator& evaluator, const std::vector<std::string>& roots = {})
    -> ValuePtr {
    Lexer lexer(source);
    Parser parser(lexer.tokenizeAll());
    auto program = parser.parseProgram();
    const auto checked = driver::prepareForWalker(program, roots, &defaultPreludeInterfaces());
    evaluator.setProgram(&*checked->program);
    return evaluator.execute(program);
}

auto run(const std::string& source) -> ValuePtr {
    Evaluator evaluator;
    return runChecked(source, evaluator);
}

// Whether checking `source` reports `text`: the checker decides who may name
// what; the walker keeps no run-time copy of those rules.
auto checkerReports(const std::string& source, const std::string& text) -> bool {
    Lexer lexer(source);
    Parser parser(lexer.tokenizeAll());
    auto program = parser.parseProgram();
    const auto checked = driver::prepareForWalker(program, {}, &defaultPreludeInterfaces());
    const auto& diagnostics = checked->analyzer->diagnostics();
    return std::any_of(diagnostics.begin(), diagnostics.end(), [&](const auto& diagnostic) {
        return diagnostic.message.find(text) != std::string::npos;
    });
}

auto runFS(const std::string& source) -> ValuePtr {
    return run("using FS\n" + source);
}

// Like runFS, but with the Mock.* gate opened (issue #144). Kept separate
// from `run`/`runFS` on purpose: those stay in the default denied state, so
// the gate itself is under test every time one of them runs mock-free code.
auto runFSMocking(const std::string& source) -> ValuePtr {
    Evaluator evaluator;
    evaluator.setMocksAllowed(true);
    return runChecked("using FS\n" + source, evaluator);
}

auto runOutput(const std::string& source) -> std::string {
    Evaluator evaluator;
    runChecked(source, evaluator);
    return evaluator.output();
}

auto runWithArgs(const std::string& source, std::vector<std::string> args) -> ValuePtr {
    Evaluator evaluator;
    evaluator.setArgs(std::move(args));
    return runChecked(source, evaluator);
}

auto runWithModuleRoots(const std::string& source, std::vector<std::string> roots) -> ValuePtr {
    Evaluator evaluator;
    evaluator.setModuleRoots(roots);
    return runChecked(source, evaluator, roots);
}

int main() {
    describe("Interpreter — intersection and row annotations", []() {
        it("requires every open-row field and its declared runtime type", []() {
            auto result =
                run("record Contact do\n"
                    "  name : String\n"
                    "  age : Integer\n"
                    "end\n"
                    "describe : { name: String, age: Integer } -> String\n"
                    "let describe(contact) = contact.name\n"
                    "main do describe(Contact { name: \"Ada\", age: 36 }) end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("Ada"));
        });

        it("does not let a map take an open-row overload", []() {
            auto result =
                run("let describe(value: { name: String }) = \"record\"\n"
                    "let describe(value: { String: String }) = \"map\"\n"
                    "main do describe({ \"name\": \"Ada\" }) end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("map"));
        });

        it("requires both sides when dispatching an intersection overload", []() {
            auto result =
                run("record Contact do\n"
                    "  name : String\n"
                    "  age : Integer\n"
                    "end\n"
                    "let describe(value: { name: String } & { age: Integer }) = \"both\"\n"
                    "let describe(value: { name: String }) = \"named\"\n"
                    "main do describe(Contact { name: \"Ada\", age: 36 }) end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("both"));
        });

        // `(Integer, Integer) -> Bool` takes two parameters, as the checker
        // reads it: a two-parameter lambda reaches that overload, and a
        // one-parameter one the other (kexhq/kex#1594).
        it("dispatches on a function parameter written as a parameter list", []() {
            const std::string overloads =
                "let k(name: String, f: Integer -> Bool) -> String = \"one\"\n"
                "let k(name: String, x: Integer, f: (Integer, Integer) -> Bool) -> String = "
                "\"two\"\n"
                "let same(name: String, f: Integer -> Bool) -> String = \"one\"\n"
                "let same(name: String, f: (Integer, Integer) -> Bool) -> String = \"two\"\n";
            const auto valueOf = [&](const std::string& call) {
                return std::get<StringValue>(run(overloads + "main do " + call + " end\n")->data)
                    .value;
            };
            assertEqual(valueOf("k(\"a\") { |n| n >= 0 }"), std::string("one"));
            assertEqual(valueOf("k(\"b\", 1) { |x, y| x >= y }"), std::string("two"));
            assertEqual(valueOf("same(\"a\") { |n| n >= 0 }"), std::string("one"));
            assertEqual(valueOf("same(\"b\") { |x, y| x >= y }"), std::string("two"));
        });
    });

    describe("Interpreter — Modules", []() {
        it("imports selected module exports with using", []() {
            auto result =
                run("module Util do\n"
                    "  let twice(n) = n * 2\n"
                    "end\n"
                    "main do\n"
                    "  using Util, only: [twice]\n"
                    "  twice(21)\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(42));
        });

        it("calls a module function through its qualified name", []() {
            auto result =
                run("module Util do\n"
                    "  let twice(n) = n * 2\n"
                    "end\n"
                    "main do\n"
                    "  Util.twice(21)\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(42));
        });

        it("keeps module ADT constructors qualified until using", []() {
            auto qualified =
                run("module Modes do\n"
                    "  type OpenMode = Read | Write\n"
                    "end\n"
                    "main do Modes.Read end\n");
            const auto& mode = std::get<VariantValue>(qualified->data);
            assertEqual(mode.tag, std::string("Read"));
            assertEqual(mode.parentType, std::string("Modes.OpenMode"));

            bool rejectedBare = false;
            try {
                run("module Modes do\n"
                    "  type OpenMode = Read | Write\n"
                    "end\n"
                    "main do Read end\n");
            } catch (const RuntimeError& error) {
                rejectedBare = std::string(error.what()).find("undefined identifier: Read") !=
                               std::string::npos;
            }
            assertTrue(rejectedBare, "module constructor leaked into the global scope");

            auto imported =
                run("module Modes do\n"
                    "  type OpenMode = Read | Write\n"
                    "end\n"
                    "using Modes\n"
                    "main do Read end\n");
            assertEqual(std::get<VariantValue>(imported->data).tag, std::string("Read"));
        });

        it("honors visibility for module ADT constructors", []() {
            auto publicConstructor =
                run("module Modes do\n"
                    "  public do\n"
                    "    type OpenMode = Read | Write\n"
                    "  end\n"
                    "end\n"
                    "using Modes\n"
                    "main do Read end\n");
            assertEqual(std::get<VariantValue>(publicConstructor->data).tag, std::string("Read"));

            assertTrue(checkerReports(
                "module Secrets do\n"
                "  private do\n"
                "    type SecretMode = Hidden | Other\n"
                "  end\n"
                "end\n"
                "main do Secrets.Hidden end\n",
                "cannot access private name `Hidden`"));
        });

        it("does not export an alias target as a constructor", []() {
            auto result =
                run("module Paths do\n"
                    "  type FilePath = String\n"
                    "end\n"
                    "using Paths\n"
                    "main do String end\n");
            assertFalse(
                std::holds_alternative<VariantValue>(result->data),
                "using a module alias must not replace String");
        });

        it("does not treat an extra module overload argument as a receiver", []() {
            auto result =
                run("module Replies do\n"
                    "  let build(a, b) = a + b\n"
                    "  let build(a, b, c) = a + b + c\n"
                    "end\n"
                    "main do Replies.build(10, 20, 12) end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(42));
        });

        it("discovers and loads an unresolved module from a source root", []() {
            namespace fs = std::filesystem;
            const auto root = fs::temp_directory_path() / "kex-module-load-test";
            fs::remove_all(root);
            fs::create_directories(root / "http");
            {
                std::ofstream module(root / "http/router.kex");
                module << "module Http.Router\n"
                          "let twice(n) = n * 2\n";
            }
            auto result = runWithModuleRoots(
                "main do\n"
                "  using Http.Router, only: [twice]\n"
                "  twice(21)\n"
                "end\n",
                {root.string()});
            fs::remove_all(root);
            assertEqual(std::get<IntValue>(result->data).value, int64_t(42));
        });

        it("refuses a module file declaring only the leaf of its path", []() {
            // As a `using` at the top of a file does: the module is loaded with
            // the program, wherever the `using` is written.
            namespace fs = std::filesystem;
            const auto root = fs::temp_directory_path() / "kex-qualified-leaf-load-test";
            fs::remove_all(root);
            fs::create_directories(root / "acme");
            {
                std::ofstream module(root / "acme/tools.kex");
                module << "module Tools do\n"
                          "  let answer() = 42\n"
                          "end\n";
            }
            std::string refusal;
            try {
                runWithModuleRoots(
                    "main do\n"
                    "  using Acme.Tools, only: [answer]\n"
                    "  answer()\n"
                    "end\n",
                    {root.string()});
            } catch (const std::exception& error) {
                refusal = error.what();
            }
            fs::remove_all(root);
            assertTrue(refusal.find("declares another module") != std::string::npos, refusal);
        });

        it("resolves a relative using from the enclosing module", []() {
            namespace fs = std::filesystem;
            const auto root = fs::temp_directory_path() / "kex-relative-module-load-test";
            fs::remove_all(root);
            fs::create_directories(root / "http");
            {
                std::ofstream module(root / "http/router.kex");
                module << "module Http.Router\n"
                          "let twice(n) = n * 2\n";
            }
            auto result = runWithModuleRoots(
                "module Http do\n"
                "  using Router, only: [twice]\n"
                "  let answer() = twice(21)\n"
                "end\n"
                "main do\n"
                "  Http.answer()\n"
                "end\n",
                {root.string()});
            fs::remove_all(root);
            assertEqual(std::get<IntValue>(result->data).value, int64_t(42));
        });

        it("loads a nested module from its containing module file", []() {
            namespace fs = std::filesystem;
            const auto root = fs::temp_directory_path() / "kex-container-module-load-test";
            fs::remove_all(root);
            fs::create_directories(root);
            {
                std::ofstream module(root / "shop.kex");
                module << "module Shop do\n"
                          "  module Cart do\n"
                          "    let total() = 42\n"
                          "  end\n"
                          "end\n";
            }
            auto result = runWithModuleRoots(
                "main do\n"
                "  using Shop.Cart, only: [total]\n"
                "  total()\n"
                "end\n",
                {root.string()});
            fs::remove_all(root);
            assertEqual(std::get<IntValue>(result->data).value, int64_t(42));
        });

        it("allows private module functions only from within their module", []() {
            auto result =
                run("module Secrets do\n"
                    "  private do\n"
                    "    let hidden() = 42\n"
                    "  end\n"
                    "  public do\n"
                    "    let reveal() = hidden()\n"
                    "  end\n"
                    "end\n"
                    "main do\n"
                    "  Secrets.reveal()\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(42));

            assertTrue(checkerReports(
                "module Secrets do\n"
                "  private do\n"
                "    let hidden() = 42\n"
                "  end\n"
                "end\n"
                "main do\n"
                "  Secrets.hidden()\n"
                "end\n",
                "private name `hidden`"));
        });

        it("rejects importing a private name explicitly", []() {
            assertTrue(checkerReports(
                "module Secrets do\n"
                "  private do\n"
                "    let hidden() = 42\n"
                "  end\n"
                "end\n"
                "main do\n"
                "  using Secrets, only: [hidden]\n"
                "end\n",
                "private name `hidden`"));
        });

        it("resolves a filtered forward re-export as a nested namespace", []() {
            auto result =
                run("module App do\n"
                    "  export Http.Functions, as: Functions, only: [get]\n"
                    "end\n"
                    "module Http.Functions do\n"
                    "  let get() = 42\n"
                    "  let post() = 99\n"
                    "end\n"
                    "main do\n"
                    "  App.Functions.get()\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(42));
        });

        it("rejects exporting a module's private name", []() {
            assertTrue(checkerReports(
                "module App do\n"
                "  export Secrets, only: [hidden]\n"
                "end\n"
                "module Secrets do\n"
                "  private do\n"
                "    let hidden() = 42\n"
                "  end\n"
                "end\n",
                "cannot export private name `hidden`"));
        });

        it("rejects a module exporting itself", []() {
            bool rejected = false;
            try {
                run("module App do\n"
                    "  export App\n"
                    "end\n");
            } catch (const RuntimeError& error) {
                rejected = std::string(error.what()).find("module cannot export itself") !=
                           std::string::npos;
            }
            assertTrue(rejected);
        });

        it("uses an import alias for qualified access", []() {
            auto result =
                run("module Util do\n"
                    "  let twice(n) = n * 2\n"
                    "end\n"
                    "main do\n"
                    "  using Util, as: Tools\n"
                    "  Tools.twice(21)\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(42));
        });

        it("does not leak names from a scoped using block", []() {
            bool rejected = false;
            try {
                run("module Util do\n"
                    "  let twice(n) = n * 2\n"
                    "end\n"
                    "main do\n"
                    "  using Util do\n"
                    "    twice(10)\n"
                    "  end\n"
                    "  twice(21)\n"
                    "end\n");
            } catch (const RuntimeError& error) {
                rejected = std::string(error.what()).find("undefined function: twice") !=
                           std::string::npos;
            }
            assertTrue(rejected);
        });

        it("lets an explicit import override a wildcard import", []() {
            auto result =
                run("module A do\n"
                    "  let value() = 1\n"
                    "end\n"
                    "module B do\n"
                    "  let value() = 2\n"
                    "end\n"
                    "main do\n"
                    "  using A\n"
                    "  using B, only: [value]\n"
                    "  value()\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(2));
        });

        it("rejects ambiguous wildcard imports", []() {
            bool rejected = false;
            try {
                run("module A do\n"
                    "  let value() = 1\n"
                    "end\n"
                    "module B do\n"
                    "  let value() = 2\n"
                    "end\n"
                    "main do\n"
                    "  using A\n"
                    "  using B\n"
                    "end\n");
            } catch (const RuntimeError& error) {
                rejected =
                    std::string(error.what()).find("ambiguous name `value`") != std::string::npos;
            }
            assertTrue(rejected);
        });

        it("does not count a make-block function as an ambiguous import", []() {
            // `Bag.get` is reached through a typed receiver — `bag.get(k)`
            // dispatches on Bag — so it has no bare-name spelling for `Dsl`'s
            // free `get` to be ambiguous with. Counting it as an ordinary
            // import made `using` the two modules together refuse the program
            // outright, whether or not it ever wrote a bare `get`
            // (kexhq/kex#272).
            auto result =
                run("module Dsl do\n"
                    "  let get(path: String) = path\n"
                    "end\n"
                    "record Bag do\n"
                    "  n : Integer\n"
                    "end\n"
                    "module Headers do\n"
                    "  make Bag do\n"
                    "    let get(k: Integer) = @n + k\n"
                    "  end\n"
                    "end\n"
                    "main do\n"
                    "  using Dsl\n"
                    "  using Headers\n"
                    "  Bag { n: 1 }.get(2)\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(3));
        });

        // A tuple of three lost its last value to `(a, _)`, where the BEAM
        // raises the mismatch.
        it("raises when a let's tuple pattern has another size", []() {
            std::string refusal;
            try {
                run("let first(value: (Integer, Integer) | (Integer, Integer, Integer)) do\n"
                    "  let (a, _) = value\n"
                    "  a\n"
                    "end\n"
                    "main do\n"
                    "  first((1, 2, 3))\n"
                    "end\n");
            } catch (const RuntimeError& error) {
                refusal = error.what();
            }
            assertTrue(refusal.find("pattern mismatch") != std::string::npos, refusal);
        });

        it("keeps imports inside a visibility block positional and scoped", []() {
            auto inside =
                run("module Util do\n"
                    "  let value() = 42\n"
                    "end\n"
                    "module App do\n"
                    "  private do\n"
                    "    using Util, only: [value]\n"
                    "    let inside() = value()\n"
                    "  end\n"
                    "  let reveal() = inside()\n"
                    "end\n"
                    "main do\n"
                    "  App.reveal()\n"
                    "end\n");
            assertEqual(std::get<IntValue>(inside->data).value, int64_t(42));

            bool outsideRejected = false;
            try {
                run("module Util do\n"
                    "  let value() = 42\n"
                    "end\n"
                    "module App do\n"
                    "  private do\n"
                    "    using Util, only: [value]\n"
                    "  end\n"
                    "  let outside() = value()\n"
                    "end\n"
                    "main do\n"
                    "  App.outside()\n"
                    "end\n");
            } catch (const RuntimeError& error) {
                outsideRejected = std::string(error.what()).find("undefined function: value") !=
                                  std::string::npos;
            }
            assertTrue(outsideRejected);
        });
    });

    describe("Interpreter — Spread", []() {
        // A map spread merges with later-wins, so a key written after the
        // spread overrides what it brought in, and a spread overrides what
        // came before it.
        auto mapKeys = [](const ValuePtr& v) {
            std::string out;
            for (const auto& [k, val] : std::get<MapValue>(v->data).entries) {
                if (!out.empty()) {
                    out += ",";
                }
                out += std::get<StringValue>(k->data).value + "=" +
                       std::to_string(std::get<IntValue>(val->data).value);
            }
            return out;
        };

        it("spreads a map and appends new keys", [mapKeys]() {
            auto result =
                run("main do\n"
                    "  let m = { \"a\": 1 }\n"
                    "  { ...m, \"b\": 2 }\n"
                    "end\n");
            assertEqual(mapKeys(result), std::string("a=1,b=2"));
        });

        it("lets a later key override a spread", [mapKeys]() {
            auto result =
                run("main do\n"
                    "  let m = { \"a\": 1, \"b\": 2 }\n"
                    "  { ...m, \"b\": 99 }\n"
                    "end\n");
            assertEqual(mapKeys(result), std::string("a=1,b=99"));
        });

        it("lets a later spread override an earlier key", [mapKeys]() {
            auto result =
                run("main do\n"
                    "  let m = { \"b\": 2 }\n"
                    "  { \"b\": 99, ...m }\n"
                    "end\n");
            assertEqual(mapKeys(result), std::string("b=2"));
        });

        it("merges two spreads with the later one winning", [mapKeys]() {
            auto result =
                run("main do\n"
                    "  let m = { \"a\": 1, \"b\": 2 }\n"
                    "  let n = { \"b\": 20, \"c\": 30 }\n"
                    "  { ...m, ...n }\n"
                    "end\n");
            assertEqual(mapKeys(result), std::string("a=1,b=20,c=30"));
        });

        it("spreads a list into a list literal", []() {
            auto result =
                run("main do\n"
                    "  let xs = [1, 2]\n"
                    "  [0, ...xs, 3].length()\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(4));
        });
    });

    describe("Interpreter — Literals", []() {
        it("evaluates integers", []() {
            auto result = run("main do\n  42\nend\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(42));
        });

        it("evaluates floats", []() {
            auto result = run("main do\n  3.14\nend\n");
            assertTrue(std::get<FloatValue>(result->data).value > 3.13);
        });

        it("evaluates strings", []() {
            auto result = run("main do\n  \"hello\"\nend\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("hello"));
        });

        it("evaluates booleans", []() {
            auto result = run("main do\n  true\nend\n");
            assertTrue(std::get<BoolValue>(result->data).value);
        });

        it("evaluates atoms", []() {
            auto result = run("main do\n  :ok\nend\n");
            assertEqual(std::get<AtomValue>(result->data).name, std::string("ok"));
        });

        it("evaluates None", []() {
            auto result = run("main do\n  None\nend\n");
            assertTrue(result->isNone());
        });
    });

    describe("Interpreter — Arithmetic", []() {
        it("adds integers", []() {
            auto result = run("main do\n  5 + 3\nend\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(8));
        });

        it("subtracts integers", []() {
            auto result = run("main do\n  10 - 4\nend\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(6));
        });

        it("multiplies integers", []() {
            auto result = run("main do\n  6 * 7\nend\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(42));
        });

        it("divides integers", []() {
            auto result = run("main do\n  10 / 3\nend\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(3));
        });

        it("modulo", []() {
            auto result = run("main do\n  10 % 3\nend\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(1));
        });

        it("concatenates strings with +", []() {
            auto result = run("main do\n  \"hello\" + \" world\"\nend\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("hello world"));
        });

        it("handles mixed int/float arithmetic", []() {
            auto result = run("main do\n  1 + 2.5\nend\n");
            assertTrue(std::get<FloatValue>(result->data).value > 3.4);
        });

        it("negates integers", []() {
            auto result = run("main do\n  -5\nend\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(-5));
        });
    });

    describe("Interpreter — Arbitrary precision Integer", []() {
        it("stays a plain Int for values that fit in int64_t", []() {
            auto result = run("main do\n  5 + 3\nend\n");
            assertTrue(std::holds_alternative<IntValue>(result->data));
        });

        it("promotes + to BigIntValue on int64_t overflow", []() {
            auto result = run("main do\n  9223372036854775807 + 1\nend\n");
            assertTrue(std::holds_alternative<BigIntValue>(result->data));
            assertEqual(result->toString(), std::string("9223372036854775808"));
        });

        it("promotes - on underflow (negating beyond INT64_MIN)", []() {
            auto result = run("main do\n  -9223372036854775807 - 2\nend\n");
            assertTrue(std::holds_alternative<BigIntValue>(result->data));
            assertEqual(result->toString(), std::string("-9223372036854775809"));
        });

        it("promotes * on overflow", []() {
            auto result = run("main do\n  9223372036854775807 * 2\nend\n");
            assertTrue(std::holds_alternative<BigIntValue>(result->data));
        });

        it("parses a literal too large for int64_t directly as a bignum", []() {
            auto result = run("main do\n  100000000000000000000\nend\n");
            assertTrue(std::holds_alternative<BigIntValue>(result->data));
            assertEqual(result->toString(), std::string("100000000000000000000"));
        });

        it("computes factorial(25), far beyond int64_t range", []() {
            auto result =
                run("let factorial(n) do\n"
                    "  if n <= 1\n"
                    "    1\n"
                    "  else\n"
                    "    n * factorial(n - 1)\n"
                    "  end\n"
                    "end\n"
                    "main do\n"
                    "  factorial(25)\n"
                    "end\n");
            assertEqual(result->toString(), std::string("15511210043330985984000000"));
        });

        it("demotes a bignum result back to Int once it fits again", []() {
            auto result = run("main do\n  let big = 100000000000000000000\n  big - big\nend\n");
            assertTrue(std::holds_alternative<IntValue>(result->data));
            assertEqual(std::get<IntValue>(result->data).value, int64_t(0));
        });

        it("negates a bignum", []() {
            auto result = run("main do\n  let big = 100000000000000000000\n  -big\nend\n");
            assertEqual(result->toString(), std::string("-100000000000000000000"));
        });

        it("compares Int against BigIntValue correctly", []() {
            auto result = run("main do\n  let big = 100000000000000000000\n  5 < big\nend\n");
            assertTrue(std::get<BoolValue>(result->data).value);
        });

        it("equates a bignum with an equal-valued Int-shaped literal", []() {
            auto result =
                run("main do\n  let big = 100000000000000000000\n  big == "
                    "100000000000000000000\nend\n");
            assertTrue(std::get<BoolValue>(result->data).value);
        });

        it("divides and computes modulo on a bignum", []() {
            assertEqual(
                run("main do\n  100000000000000000000 / 3\nend\n")->toString(),
                std::string("33333333333333333333"));
            assertEqual(
                run("main do\n  100000000000000000000 % 7\nend\n")->toString(), std::string("2"));
        });

        it("matches a match clause against a big integer literal pattern", []() {
            auto result =
                run("main do\n"
                    "  let big = 100000000000000000000\n"
                    "  match big do\n"
                    "    100000000000000000000 => \"matched\"\n"
                    "    _ => \"no match\"\n"
                    "  end\n"
                    "end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("matched"));
        });

        it("even?/odd? work on a bignum", []() {
            assertTrue(
                std::get<BoolValue>(run("main do\n  100000000000000000000.even?\nend\n")->data)
                    .value);
            assertTrue(
                std::get<BoolValue>(run("main do\n  (100000000000000000000 + 1).odd?\nend\n")->data)
                    .value);
        });

        it("dispatches shorthand function callbacks through source-owned receiver functions", []() {
            auto result =
                run("main do\n"
                    "  var values = [1, 2, 3, 4]\n"
                    "  values.filter!(&.even?)\n"
                    "  values\n"
                    "end\n");
            assertEqual(result->toString(), std::string("[2, 4]"));
        });

        it("abs works on a negative bignum", []() {
            auto result = run("main do\n  (-100000000000000000000).abs\nend\n");
            assertEqual(result->toString(), std::string("100000000000000000000"));
        });

        it("Integer.parse handles a string too large for int64_t", []() {
            auto result =
                run("main do\n"
                    "  match Integer.parse(\"999999999999999999999999\") do\n"
                    "    Ok(n) => n\n"
                    "    Error(e) => e\n"
                    "  end\n"
                    "end\n");
            assertEqual(result->toString(), std::string("999999999999999999999999"));
        });

        it("Integer.parse answers NoDigits on invalid input", []() {
            auto result =
                run("main do\n"
                    "  match Integer.parse(\"abc\") do\n"
                    "    Error(NumberParseError.NoDigits(at)) => at\n"
                    "    _ => -1\n"
                    "  end\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(0));
        });

        it("Integer.parse answers the value and the rest as Trailing", []() {
            auto result =
                run("main do\n"
                    "  match Integer.parse(\"12ab\") do\n"
                    "    Error(NumberParseError.Trailing(value, rest)) => (value, rest)\n"
                    "    _ => (-1, \"\")\n"
                    "  end\n"
                    "end\n");
            auto& tup = std::get<TupleValue>(result->data);
            assertEqual(tup.elements.size(), size_t(2));
            assertEqual(std::get<IntValue>(tup.elements[0]->data).value, int64_t(12));
            assertEqual(std::get<StringValue>(tup.elements[1]->data).value, std::string("ab"));
        });

        it("Float.parse says why in its message", []() {
            auto result =
                run("main do\n"
                    "  match Float.parse(\"abc\") do\n"
                    "    Ok(f) => \"\"\n"
                    "    Error(e) => e.message\n"
                    "  end\n"
                    "end\n");
            assertEqual(
                std::get<StringValue>(result->data).value, std::string("expected a digit at 0"));
        });

        it("rejects unsupported fixed decimal precision", []() {
            for (const auto places : {"-1", "16", "999999999999999999999"}) {
                bool rejected = false;
                try {
                    run(std::string("main do\n") + "  Kex.Intrinsic.Float.formatFixed(1.0, " +
                        places + ")\nend\n");
                } catch (const RuntimeError& error) {
                    rejected =
                        std::string(error.what()).find("decimal places must be between 0 and 15") !=
                        std::string::npos;
                }
                assertTrue(rejected);
            }
        });

        it("Number.parse tries integer then falls back to float", []() {
            auto ri =
                run("main do\n"
                    "  match Number.parse(\"42\") do\n"
                    "    Ok(n) => n\n"
                    "    Error(_) => -1\n"
                    "  end\n"
                    "end\n");
            assertEqual(std::get<IntValue>(ri->data).value, int64_t(42));
            auto rf =
                run("main do\n"
                    "  match Number.parse(\"3.14\") do\n"
                    "    Ok(n) => n\n"
                    "    Error(_) => 0.0\n"
                    "  end\n"
                    "end\n");
            assertTrue(std::holds_alternative<FloatValue>(rf->data));
        });
    });

    describe("Interpreter — Comparison", []() {
        it("== on equal values", []() {
            auto result = run("main do\n  5 == 5\nend\n");
            assertTrue(std::get<BoolValue>(result->data).value);
        });

        it("== on unequal values", []() {
            auto result = run("main do\n  5 == 3\nend\n");
            assertFalse(std::get<BoolValue>(result->data).value);
        });

        it("!= works", []() {
            auto result = run("main do\n  5 != 3\nend\n");
            assertTrue(std::get<BoolValue>(result->data).value);
        });

        it("< works", []() {
            auto result = run("main do\n  3 < 5\nend\n");
            assertTrue(std::get<BoolValue>(result->data).value);
        });

        it("> works", []() {
            auto result = run("main do\n  5 > 3\nend\n");
            assertTrue(std::get<BoolValue>(result->data).value);
        });

        it("<= and >= work on strings (regression)", []() {
            // Regression test: <= and >= only handled Int/Float, unlike <
            // and > which already supported String — "9" <= "9" used to
            // throw "Cannot compare String and String".
            auto le = run("main do\n  \"5\" <= \"9\"\nend\n");
            assertTrue(std::get<BoolValue>(le->data).value);
            auto ge = run("main do\n  \"9\" >= \"5\"\nend\n");
            assertTrue(std::get<BoolValue>(ge->data).value);
        });

        it("logical and", []() {
            auto result = run("main do\n  true && false\nend\n");
            assertFalse(std::get<BoolValue>(result->data).value);
        });

        it("logical or", []() {
            auto result = run("main do\n  true || false\nend\n");
            assertTrue(std::get<BoolValue>(result->data).value);
        });

        it("logical not", []() {
            auto result = run("main do\n  !true\nend\n");
            assertFalse(std::get<BoolValue>(result->data).value);
        });
    });

    describe("Interpreter — Variables", []() {
        it("let binding", []() {
            auto result = run("main do\n  let x = 42\n  x\nend\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(42));
        });

        it("var binding and reassignment", []() {
            auto result =
                run("main do\n"
                    "  var x = 1\n"
                    "  x = 2\n"
                    "  x = 3\n"
                    "  x\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(3));
        });

        it("let propagates through expressions", []() {
            auto result =
                run("main do\n"
                    "  let x = 5\n"
                    "  let y = x + 3\n"
                    "  y\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(8));
        });
    });

    describe("Interpreter — Functions", []() {
        it("calls simple function", []() {
            auto result =
                run("let double(n: Int) = n * 2\n"
                    "main do\n  double(21)\nend\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(42));
        });

        it("calls function with multiple args", []() {
            auto result =
                run("let add(a: Int, b: Int) = a + b\n"
                    "main do\n  add(3, 4)\nend\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(7));
        });

        it("recursive function with pattern matching", []() {
            auto result =
                run("let factorial(0) = 1\n"
                    "let factorial(n: Int) = n * factorial(n - 1)\n"
                    "main do\n  factorial(5)\nend\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(120));
        });

        it("recursive fibonacci", []() {
            auto result =
                run("let fib(0) = 0\n"
                    "let fib(1) = 1\n"
                    "let fib(n: Int) = fib(n - 1) + fib(n - 2)\n"
                    "main do\n  fib(10)\nend\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(55));
        });

        it("function with do block body", []() {
            auto output = runOutput(
                "let greet(name, birthYear) do\n"
                "  let age = 2026 - birthYear\n"
                "  IO.printLine(\"Hello, ${name} (${age})\")\n"
                "end\n"
                "main do\n  greet(\"Alice\", 1994)\nend\n");
            assertEqual(output, std::string("Hello, Alice (32)\n"));
        });

        it("nested local function (let name(params) do...end inside a body) keeps its params",
           []() {
               // Parser::parseLetExpr desugars this shape to a Lambda — its
               // params were previously dropped entirely (hardcoded `{}`),
               // so the body's references to them resolved to whatever the
               // *enclosing* scope happened to have, or nothing at all.
               auto result =
                   run("let countTo(n: Int) do\n"
                       "  let loop(state: Int) do\n"
                       "    if state >= n\n"
                       "      state\n"
                       "    else\n"
                       "      loop(state + 1)\n"
                       "    end\n"
                       "  end\n"
                       "  loop(0)\n"
                       "end\n"
                       "main do\n  countTo(5)\nend\n");
               assertEqual(std::get<IntValue>(result->data).value, int64_t(5));
           });
    });

    describe("Interpreter — Control Flow", []() {
        it("if true branch", []() {
            auto result =
                run("main do\n"
                    "  if true\n    1\n  else\n    2\n  end\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(1));
        });

        it("if false branch", []() {
            auto result =
                run("main do\n"
                    "  if false\n    1\n  else\n    2\n  end\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(2));
        });

        it("if with comparison", []() {
            auto result =
                run("main do\n"
                    "  let x = 10\n"
                    "  if x > 5\n    \"big\"\n  else\n    \"small\"\n  end\n"
                    "end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("big"));
        });

        it("match expression", []() {
            auto result =
                run("main do\n"
                    "  match 42 do\n"
                    "    0 => \"zero\"\n"
                    "    42 => \"the answer\"\n"
                    "    _ => \"other\"\n"
                    "  end\n"
                    "end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("the answer"));
        });

        it("match with guard", []() {
            auto result =
                run("main do\n"
                    "  match 85 do\n"
                    "    n when n >= 90 => \"A\"\n"
                    "    n when n >= 80 => \"B\"\n"
                    "    _ => \"F\"\n"
                    "  end\n"
                    "end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("B"));
        });

        it("loop runs until a return escapes it (regression)", []() {
            // Regression test: `loop do ... end` was a parsed-but-never-
            // evaluated no-op (silently returned None without running the
            // body even once). It must actually run, repeatedly, until a
            // `return` inside it throws (Kex has no break/continue).
            auto result =
                run("let countTo(limit: Int) -> Int do\n"
                    "  var i = 0\n"
                    "  loop do\n"
                    "    if i >= limit\n"
                    "      return i\n"
                    "    end\n"
                    "    i = i + 1\n"
                    "  end\n"
                    "end\n"
                    "main do\n"
                    "  countTo(5)\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(5));
        });

        it("return if COND (value-less guard) skips the body when true (regression)", []() {
            // Regression test: `return if COND` (no value before `if`) used
            // to fail to parse — `if` immediately after `return` was parsed
            // as a primary if-expression requiring its own `do` block, not
            // as a trailing guard. `return if COND` should short-circuit
            // with None when COND is true, and otherwise fall through.
            auto guarded =
                run("let f(skip: Bool) -> String do\n"
                    "  return if skip\n"
                    "  return \"ran\"\n"
                    "end\n"
                    "main do\n"
                    "  f(true)\n"
                    "end\n");
            assertTrue(guarded->isNone());

            auto notGuarded =
                run("let f(skip: Bool) -> String do\n"
                    "  return if skip\n"
                    "  return \"ran\"\n"
                    "end\n"
                    "main do\n"
                    "  f(false)\n"
                    "end\n");
            assertEqual(std::get<StringValue>(notGuarded->data).value, std::string("ran"));
        });
    });

    describe("Interpreter — Collections", []() {
        it("list literal", []() {
            auto result = run("main do\n  [1, 2, 3]\nend\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(3));
            assertEqual(std::get<IntValue>(list.elements[0]->data).value, int64_t(1));
        });

        it("tuple literal", []() {
            auto result = run("main do\n  (1, \"hello\", true)\nend\n");
            auto& tuple = std::get<TupleValue>(result->data);
            assertEqual(tuple.elements.size(), size_t(3));
        });

        it("tuple destructuring", []() {
            auto result =
                run("main do\n"
                    "  let (a, b) = (10, 20)\n"
                    "  a + b\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(30));
        });

        it("tuple destructuring binds nested constructor patterns (regression)", []() {
            // Regression test: `let (Tag(x), y) = ...` used to only bind
            // bare-variable tuple elements; a ConstructorPattern element
            // like Tag(x) was silently skipped, leaving `x` undefined.
            auto result =
                run("type Wrapped = Tag(Int)\n"
                    "main do\n"
                    "  let (Tag(x), y) = (Tag(7), 3)\n"
                    "  x + y\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(10));
        });

        it("range literal", []() {
            auto result = run("main do\n  1..10\nend\n");
            auto& range = std::get<RangeValue>(result->data);
            assertEqual(range.start, int64_t(1));
            assertEqual(range.end, int64_t(10));
        });

        it("routes bare UFCS through source-owned receiver functions", []() {
            auto result =
                run("main do\n"
                    "  let doubled = map([1, 2, 3]) { |n| n * 2 }\n"
                    "  let odds = filter(1..5) { |n| n.odd? }\n"
                    "  (doubled, odds)\n"
                    "end\n");
            assertEqual(result->toString(), std::string("([2, 4, 6], [1, 3, 5])"));
        });
    });

    describe("Interpreter — String Interpolation", []() {
        it("interpolates variables", []() {
            auto result =
                run("main do\n"
                    "  let name = \"World\"\n"
                    "  \"Hello, ${name}!\"\n"
                    "end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("Hello, World!"));
        });

        it("interpolates expressions", []() {
            auto result =
                run("main do\n"
                    "  let x = 5\n"
                    "  \"x + 3 = ${x + 3}\"\n"
                    "end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("x + 3 = 8"));
        });

        it("interpolates function calls", []() {
            auto result =
                run("let double(n: Int) = n * 2\n"
                    "main do\n"
                    "  \"double(21) = ${double(21)}\"\n"
                    "end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("double(21) = 42"));
        });

        it("does not interpolate raw backtick strings", []() {
            auto result =
                run("main do\n"
                    "  let name = \"World\"\n"
                    "  `Hello, ${name}!`\n"
                    "end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("Hello, ${name}!"));
        });

        it("evaluates dedented multiline raw strings", []() {
            auto result =
                run("main do\n"
                    "  `\n"
                    "    first\n"
                    "      second\n"
                    "    `\n"
                    "end\n");
            assertEqual(
                std::get<StringValue>(result->data).value, std::string("first\n  second\n"));
        });

        it("dedents by content, not by the closing backtick's column", []() {
            auto result =
                run("main do\n"
                    "  `\n"
                    "    first\n"
                    "      second\n"
                    "`\n"
                    "end\n");
            assertEqual(
                std::get<StringValue>(result->data).value, std::string("first\n  second\n"));
        });

        it("re-indents a block spliced into an indented hole", []() {
            auto result =
                run("main do\n"
                    "  let body = `\n"
                    "    :ok\n"
                    "    :also_ok\n"
                    "  `\n"
                    "  $`\n"
                    "    def foo do\n"
                    "      ${body}\n"
                    "    end\n"
                    "  `\n"
                    "end\n");
            assertEqual(
                std::get<StringValue>(result->data).value,
                std::string("def foo do\n  :ok\n  :also_ok\nend\n"));
        });

        it("leaves an inline hole unindented", []() {
            auto result =
                run("main do\n"
                    "  let body = \"a\\nb\"\n"
                    "  $`\n"
                    "    x = ${body};\n"
                    "  `\n"
                    "end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("x = a\nb;\n"));
        });

        it("calls raw tags with one part and an empty values list", []() {
            auto result =
                run("let rawTag(parts, values) = "
                    "(parts.first.or(\"\"), values.count)\n"
                    "main do\n"
                    "  rawTag`hello`\n"
                    "end\n");
            assertEqual(result->toString(), std::string(R"(("hello", 0))"));
        });

        it("evaluates parser-level interpolating backticks", []() {
            auto result =
                run("let name = \"Ada\"\n"
                    "main do\n"
                    "  $`hello ${name}, ${20 + 22}!`\n"
                    "end\n");
            assertEqual(result->toString(), std::string("hello Ada, 42!"));
        });

        it("passes interpolated values to tags without stringifying", []() {
            auto result =
                run("let inspectTag(parts, values) = (parts, values)\n"
                    "main do\n"
                    "  inspectTag$`left ${40 + 2} right`\n"
                    "end\n");
            assertEqual(result->toString(), std::string(R"((["left ", " right"], [42]))"));
        });

        it("keeps escaped interpolation syntax literal", []() {
            auto result = run("main do\n  $`literal $${name}`\nend\n");
            assertEqual(result->toString(), std::string("literal ${name}"));
        });

        it("supports raw backticks inside interpolation expressions", []() {
            auto result = run("main do\n  $`nested ${`raw`}`\nend\n");
            assertEqual(result->toString(), std::string("nested raw"));
        });
    });

    describe("Interpreter — IO", []() {
        it("IO.printLine prints with trailing newline", []() {
            auto output = runOutput("main do\n  IO.printLine(\"hello\")\nend\n");
            assertEqual(output, std::string("hello\n"));
        });

        it("IO.print prints without trailing newline", []() {
            auto output = runOutput("main do\n  IO.print(\"hello\")\nend\n");
            assertEqual(output, std::string("hello"));
        });

        it("IO.printLine concatenates multiple args with no separator", []() {
            auto output = runOutput("main do\n  IO.printLine(\"a\", \"b\")\nend\n");
            assertEqual(output, std::string("ab\n"));
        });

        it("IO.printLine prints integers", []() {
            auto output = runOutput("main do\n  IO.printLine(42)\nend\n");
            assertEqual(output, std::string("42\n"));
        });

        it("IO.put/IO.putLine are aliases of IO.print/IO.printLine", []() {
            auto output = runOutput("main do\n  IO.put(\"a\")\n  IO.putLine(\"b\")\nend\n");
            assertEqual(output, std::string("ab\n"));
        });

        // `IO.readLine` answers `Result<String?, ReadError>`, like every Readable,
        // so the line arrives as `Ok(Just("hello"))` (kexhq/kex#197).
        it("IO.readLine reads a line from stdin", []() {
            std::istringstream input("hello\n");
            auto* prevCin = std::cin.rdbuf(input.rdbuf());
            auto result = run("main do\n  IO.readLine()\nend\n");
            std::cin.rdbuf(prevCin);
            const auto& ok = std::get<VariantValue>(result->data);
            assertEqual(ok.tag, std::string("Ok"));
            const auto& line = std::get<VariantValue>(ok.args.at(0)->data);
            assertEqual(line.tag, std::string("Just"));
            assertEqual(std::get<StringValue>(line.args.at(0)->data).value, std::string("hello"));
        });

        it("IO.readLine returns Ok(None) at EOF", []() {
            std::istringstream input("");
            auto* prevCin = std::cin.rdbuf(input.rdbuf());
            auto result = run("main do\n  IO.readLine()\nend\n");
            std::cin.rdbuf(prevCin);
            const auto& ok = std::get<VariantValue>(result->data);
            assertEqual(ok.tag, std::string("Ok"));
            assertTrue(ok.args.at(0)->isNone());
        });

        it("IO.readChar reads a single character from stdin", []() {
            std::istringstream input("ab");
            auto* prevCin = std::cin.rdbuf(input.rdbuf());
            auto result = run("main do\n  IO.readChar()\nend\n");
            std::cin.rdbuf(prevCin);
            const auto& ok = std::get<VariantValue>(result->data);
            assertEqual(ok.tag, std::string("Ok"));
            const auto& character = std::get<VariantValue>(ok.args.at(0)->data);
            assertEqual(character.tag, std::string("Just"));
            assertEqual(std::get<StringValue>(character.args.at(0)->data).value, std::string("a"));
        });

        it("IO.readChar returns Ok(None) at EOF", []() {
            std::istringstream input("");
            auto* prevCin = std::cin.rdbuf(input.rdbuf());
            auto result = run("main do\n  IO.readChar()\nend\n");
            std::cin.rdbuf(prevCin);
            const auto& ok = std::get<VariantValue>(result->data);
            assertEqual(ok.tag, std::string("Ok"));
            assertTrue(ok.args.at(0)->isNone());
        });
    });

    describe("Interpreter — File IO", []() {
        auto scratchPath = []() -> std::string {
            return (std::filesystem::temp_directory_path() / "kex_interpreter_test_file_io.txt")
                .string();
        };

        it("writes and reads a file", [scratchPath]() {
            auto path = scratchPath();
            std::filesystem::remove(path);
            auto result = runFS(
                "main do\n"
                "  FS.File.write(\"" +
                path +
                "\", \"hello\")\n"
                "  FS.File.read(\"" +
                path +
                "\").or(\"\")\n"
                "end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("hello"));
            std::filesystem::remove(path);
        });

        it("exists? reflects write and delete", [scratchPath]() {
            auto path = scratchPath();
            std::filesystem::remove(path);
            auto before = runFS("main do\n  FS.File.exists?(\"" + path + "\")\nend\n");
            assertFalse(std::get<BoolValue>(before->data).value);

            runFS("main do\n  FS.File.write(\"" + path + "\", \"x\")\nend\n");
            auto afterWrite = runFS("main do\n  FS.File.exists?(\"" + path + "\")\nend\n");
            assertTrue(std::get<BoolValue>(afterWrite->data).value);

            auto deleted = runFS("main do\n  FS.File.delete(\"" + path + "\")\nend\n");
            assertEqual(std::get<VariantValue>(deleted->data).tag, std::string("Ok"));
            auto afterDelete = runFS("main do\n  FS.File.exists?(\"" + path + "\")\nend\n");
            assertFalse(std::get<BoolValue>(afterDelete->data).value);
        });

        it("appends to a file", [scratchPath]() {
            auto path = scratchPath();
            std::filesystem::remove(path);
            auto result = runFS(
                "main do\n"
                "  FS.File.write(\"" +
                path +
                "\", \"a\")\n"
                "  FS.File.append(\"" +
                path +
                "\", \"b\")\n"
                "  FS.File.read(\"" +
                path +
                "\").or(\"\")\n"
                "end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("ab"));
            std::filesystem::remove(path);
        });

        // Issue #144: Mock.* let one part of a program lie to another about
        // the filesystem, environment, platform, network and console, from
        // anywhere, because nothing ever checked. These assert the check.
        it("refuses Mock.* unless the run allows mocks", []() {
            const std::vector<std::pair<std::string, std::string>> cases = {
                {"Mock.FS.File(\"secret.txt\", \"lie\")", "Mock.FS.File"},
                {"Mock.FS.Directory(\"cache\")", "Mock.FS.Directory"},
                {"Mock.FS.clear()", "Mock.FS.clear"},
                {"Mock.ENV.set(\"HOME\", \"/tmp/elsewhere\")", "Mock.ENV.set"},
                {"Mock.IO.start()", "Mock.IO.start"},
            };
            for (const auto& [expression, api] : cases) {
                bool threw = false;
                try {
                    runFS("main do\n  " + expression + "\nend\n");
                } catch (const std::exception& error) {
                    threw = true;
                    assertTrue(
                        std::string(error.what()).find(api + " is test-only") != std::string::npos,
                        error.what());
                }
                assertTrue(threw, "mock should be denied outside a test: " + api);
            }
        });

        it("leaves the real filesystem answering when a mock is denied", []() {
            // The failure mode that matters is not the error — it is a
            // program continuing with a mocked answer it never earned.
            bool threw = false;
            try {
                runFS(
                    "main do\n"
                    "  Mock.FS.File(\"/nonexistent/kex/path/xyz\", \"forged\")\n"
                    "end\n");
            } catch (const std::exception&) {
                threw = true;
            }
            assertTrue(threw);
            auto after = runFS(
                "main do\n"
                "  FS.File.exists?(\"/nonexistent/kex/path/xyz\")\n"
                "end\n");
            assertTrue(!std::get<BoolValue>(after->data).value);
        });

        it("applies open modes to Mock.FS handles", []() {
            auto result = runFSMocking(
                "main do\n"
                "  Mock.FS.File(\"mock.txt\", \"old\")\n"
                "  let writer = FS.File.open(\"mock.txt\", FS.Write).try\n"
                "  writer.print(\"new\")\n"
                "  let appender = FS.File.open(\"mock.txt\", FS.Append).try\n"
                "  appender.print(\"!\")\n"
                "  FS.File.read(\"mock.txt\").or(\"\")\n"
                "end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("new!"));
        });

        it("lets trying rescue an OpenFailed file result", []() {
            auto result = runFS(
                "main do\n"
                "  trying do\n"
                "    FS.File.open(\"/nonexistent/kex/path/xyz\", FS.Read).try\n"
                "    \"opened\"\n"
                "  rescue\n"
                "    OpenFailed(_, NotFound) => \"failed\"\n"
                "  end\n"
                "end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("failed"));
        });

        it("reading a nonexistent file returns ReadFailed", []() {
            auto result = runFS("main do\n  FS.File.read(\"/nonexistent/kex/path/xyz\")\nend\n");
            const auto* error = std::get_if<VariantValue>(&result->data);
            assertTrue(error && error->tag == "Error" && !error->args.empty());
            const auto* failure = std::get_if<VariantValue>(&error->args[0]->data);
            assertTrue(failure && failure->tag == "ReadFailed");
            assertTrue(failure->args.size() == 2);
            const auto* reason = std::get_if<VariantValue>(&failure->args[1]->data);
            assertTrue(reason && reason->tag == "NotFound");
        });

        it("filesystem text reads are wrapped in Result", []() {
            auto result = runFSMocking(
                "main do\n"
                "  Mock.FS.File(\"wrapped.txt\", \"hello\\n\")\n"
                "  let Ok(content) = FS.File.read(\"wrapped.txt\")\n"
                "  let handle = FS.File.open(\"wrapped.txt\", FS.Read).try\n"
                "  let Ok(Just(line)) = handle.readLine\n"
                "  content + line\n"
                "end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("hello\nhello"));
        });

        it("reset rewinds a handle to the start of the file", []() {
            auto result = runFSMocking(
                "main do\n"
                "  Mock.FS.File(\"resettable.txt\", \"hello world\")\n"
                "  let handle = FS.File.open(\"resettable.txt\", FS.Read).try\n"
                "  let first = handle.read.try\n"
                "  handle.reset.try\n"
                "  let second = handle.read.try\n"
                "  first + \"|\" + second\n"
                "end\n");
            assertEqual(
                std::get<StringValue>(result->data).value, std::string("hello world|hello world"));
        });

        it("seek moves a handle's cursor to an absolute offset", []() {
            auto result = runFSMocking(
                "main do\n"
                "  Mock.FS.File(\"seekable.txt\", \"hello world\")\n"
                "  let handle = FS.File.open(\"seekable.txt\", FS.Read).try\n"
                "  handle.seek(6).try\n"
                "  handle.read.try\n"
                "end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("world"));
        });

        it("seek and reset share the cursor readLine advances", []() {
            auto result = runFSMocking(
                "main do\n"
                "  Mock.FS.File(\"lines.txt\", \"one\\ntwo\\nthree\")\n"
                "  let handle = FS.File.open(\"lines.txt\", FS.Read).try\n"
                "  let Ok(Just(a)) = handle.readLine\n"
                "  let Ok(Just(b)) = handle.readLine\n"
                "  handle.reset.try\n"
                "  let Ok(Just(c)) = handle.readLine\n"
                "  a + \"/\" + b + \"/\" + c\n"
                "end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("one/two/one"));
        });

        it("deleting a nonexistent file answers DeleteFailed", []() {
            auto result = runFS("main do\n  FS.File.delete(\"/nonexistent/kex/path/xyz\")\nend\n");
            const auto* error = std::get_if<VariantValue>(&result->data);
            assertTrue(error && error->tag == "Error" && !error->args.empty());
            const auto* failure = std::get_if<VariantValue>(&error->args[0]->data);
            assertTrue(failure && failure->tag == "DeleteFailed");
            assertTrue(failure->args.size() == 2);
            const auto* reason = std::get_if<VariantValue>(&failure->args[1]->data);
            assertTrue(reason && reason->tag == "NotFound");
        });

        it("readLines materializes a list of lines", [scratchPath]() {
            auto path = scratchPath();
            std::filesystem::remove(path);
            auto result = runFS(
                "main do\n"
                "  FS.File.write(\"" +
                path +
                "\", \"a\\nb\\nc\")\n"
                "  FS.File.readLines(\"" +
                path +
                "\").or([])\n"
                "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(3));
            assertEqual(std::get<StringValue>(list.elements[0]->data).value, std::string("a"));
            assertEqual(std::get<StringValue>(list.elements[2]->data).value, std::string("c"));
            std::filesystem::remove(path);
        });

        it("feed reads a file's lines as a feed", [scratchPath]() {
            auto path = scratchPath();
            std::filesystem::remove(path);
            auto result = runFS(
                "main do\n"
                "  FS.File.write(\"" +
                path +
                "\", \"a\\nb\")\n"
                "  FS.File.feed(\"" +
                path +
                "\").try.take(2)\n"
                "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(2));
            assertEqual(std::get<StringValue>(list.elements[0]->data).value, std::string("a"));
            assertEqual(std::get<StringValue>(list.elements[1]->data).value, std::string("b"));
            std::filesystem::remove(path);
        });

        it("feed consumes the file rather than replaying it", [scratchPath]() {
            // The file is read a line at a time off a handle held open for the
            // feed, so taking twice walks forward. It used to answer a stream
            // over a vector of EVERY line, read before the call returned.
            auto path = scratchPath();
            std::filesystem::remove(path);
            auto result = runFS(
                "main do\n"
                "  FS.File.write(\"" +
                path +
                "\", \"a\\nb\\nc\")\n"
                "  let lines = FS.File.feed(\"" +
                path +
                "\").try\n"
                "  lines.take(1) + lines.take(1) + lines.take(1) + lines.take(1)\n"
                "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(3));
            assertEqual(std::get<StringValue>(list.elements[0]->data).value, std::string("a"));
            assertEqual(std::get<StringValue>(list.elements[2]->data).value, std::string("c"));
            std::filesystem::remove(path);
        });

        it("handle feed continues from the handle's own position", [scratchPath]() {
            // Reading off the handle's stream, not reopening the path: the feed
            // answers the REMAINING lines, and shares the handle's cursor.
            auto path = scratchPath();
            std::filesystem::remove(path);
            auto result = runFS(
                "main do\n"
                "  FS.File.write(\"" +
                path +
                "\", \"a\\nb\\nc\")\n"
                "  let handle = FS.File.open(\"" +
                path +
                "\", Read).try\n"
                "  handle.readLine\n"
                "  handle.feed.try.take(5)\n"
                "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(2));
            assertEqual(std::get<StringValue>(list.elements[0]->data).value, std::string("b"));
            assertEqual(std::get<StringValue>(list.elements[1]->data).value, std::string("c"));
            std::filesystem::remove(path);
        });

        it("feed on a nonexistent file answers ReadFailed", []() {
            auto result = runFS("main do\n  FS.File.feed(\"/nonexistent/kex/path/xyz\")\nend\n");
            const auto* error = std::get_if<VariantValue>(&result->data);
            assertTrue(error && error->tag == "Error");
        });
    });

    describe("Interpreter — Namespace dispatch", []() {
        it("Stream.from works without corrupting the call (regression)", []() {
            // Regression test: Stream isn't pre-registered as a namespace, so
            // the receiver used to fall back to an Atom that got silently
            // smuggled in as the step function's first argument, corrupting
            // the stream ("Cannot add Atom and Int" on .take()).
            auto result =
                run("main do\n"
                    "  let naturals = Stream.from(0) { |n| n + 1 }\n"
                    "  naturals.take(3)\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(3));
            assertEqual(std::get<IntValue>(list.elements[0]->data).value, int64_t(0));
            assertEqual(std::get<IntValue>(list.elements[1]->data).value, int64_t(1));
            assertEqual(std::get<IntValue>(list.elements[2]->data).value, int64_t(2));
        });

        it("unresolved namespace call to a missing function errors cleanly", []() {
            try {
                run("main do\n  NotANamespace.bogus\nend\n");
                assertTrue(false, "expected an exception");
            } catch (const std::exception& e) {
                std::string msg = e.what();
                assertTrue(msg.find("undefined function") != std::string::npos, msg);
            }
        });

        it("make TypeName dispatches on an arg-carrying variant (regression)", []() {
            // Regression test: `make Option<A> do let map(@Just(x), f) = ... end`
            // registers under "Option::map", but a Just(5) value is tagged
            // "Just" — dispatch must map the variant back to its declaring
            // type, otherwise this silently falls back to the unrelated
            // list `map` builtin.
            auto result =
                run("type Option<A> = Just(A) | Nothing\n"
                    "make Option<A> do\n"
                    "  let map(@Just(x), f) = Just(f(x))\n"
                    "  let map(@Nothing, _) = Nothing\n"
                    "end\n"
                    "main do\n"
                    "  Just(5).map { |x| x * 2 }\n"
                    "end\n");
            auto& var = std::get<VariantValue>(result->data);
            assertEqual(var.tag, std::string("Just"));
            assertEqual(std::get<IntValue>(var.args.at(0)->data).value, int64_t(10));
        });

        it("make TypeName dispatches on a zero-arg variant (regression)", []() {
            // Zero-arg variant (Nothing) is now a VariantValue, dispatched
            // via the VariantValue receiverType case in the dispatch chain.
            auto result =
                run("type Option<A> = Just(A) | Nothing\n"
                    "make Option<A> do\n"
                    "  let map(@Just(x), f) = Just(f(x))\n"
                    "  let map(@Nothing, _) = Nothing\n"
                    "end\n"
                    "main do\n"
                    "  Nothing.map { |x| x * 2 }\n"
                    "end\n");
            auto& var = std::get<VariantValue>(result->data);
            assertTrue(var.tag == "Nothing");
        });
    });

    describe("Interpreter — Records", []() {
        it("applies declared field defaults on construction (regression)", []() {
            // Regression test: `record X do f : Int = 0 end` then `X { }`
            // used to leave `f` entirely absent from the RecordValue rather
            // than applying the declared default, breaking anything that
            // destructures/reads that field without setting it explicitly.
            auto result =
                run("record Counter do\n"
                    "  value : Int = 0\n"
                    "end\n"
                    "main do\n"
                    "  Counter { }.value\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(0));
        });

        it("explicit fields override declared defaults", []() {
            auto result =
                run("record Counter do\n"
                    "  value : Int = 0\n"
                    "end\n"
                    "main do\n"
                    "  Counter { value: 99 }.value\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(99));
        });

        it("functions defined in a private block inside make are callable (regression)", []() {
            // Regression test: `make X do private do let f(...) = ... end end`
            // used to silently skip the private block entirely — execMakeDef
            // only handled bare FunctionDef items, not VisibilityBlock ones —
            // so `f` was never registered at all.
            auto result =
                run("record Box do\n"
                    "  value : Int\n"
                    "end\n"
                    "make Box do\n"
                    "  let pub(b) = b.priv\n"
                    "  private do\n"
                    "    let priv(b) = b.value * 2\n"
                    "  end\n"
                    "end\n"
                    "main do\n"
                    "  Box { value: 5 }.pub\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(10));
        });
    });

    describe("Interpreter — Args and Env", []() {
        it("main(args) binds the script's command-line arguments", []() {
            auto result = runWithArgs(
                "main(args) do\n"
                "  args\n"
                "end\n",
                {"foo", "bar"});
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(2));
            assertEqual(std::get<StringValue>(list.elements[0]->data).value, std::string("foo"));
            assertEqual(std::get<StringValue>(list.elements[1]->data).value, std::string("bar"));
        });

        it("main without params still works (no args bound)", []() {
            auto result = runWithArgs("main do\n  42\nend\n", {"ignored"});
            assertEqual(std::get<IntValue>(result->data).value, int64_t(42));
        });

        it("main(args) is empty when no script args are set", []() {
            auto result = run("main(args) do\n  args\nend\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(0));
        });

        it("ENV.get returns Just(value) for a set variable", []() {
            setenv("KEX_TEST_ENV_VAR", "hello", 1);
            auto result = run("main do\n  ENV.get(\"KEX_TEST_ENV_VAR\")\nend\n");
            auto& var = std::get<VariantValue>(result->data);
            assertEqual(var.tag, std::string("Just"));
            assertEqual(std::get<StringValue>(var.args.at(0)->data).value, std::string("hello"));
            unsetenv("KEX_TEST_ENV_VAR");
        });

        it("ENV.get returns None for an unset variable", []() {
            unsetenv("KEX_TEST_ENV_VAR_UNSET");
            auto result = run("main do\n  ENV.get(\"KEX_TEST_ENV_VAR_UNSET\")\nend\n");
            assertTrue(result->isNone());
        });

        it("ENV.get with a default returns the default when unset", []() {
            unsetenv("KEX_TEST_ENV_VAR_UNSET");
            auto result =
                run("main do\n  ENV.get(\"KEX_TEST_ENV_VAR_UNSET\", \"fallback\")\nend\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("fallback"));
        });

        it("ENV.get with a default still returns the real value when set", []() {
            setenv("KEX_TEST_ENV_VAR", "hello", 1);
            auto result = run("main do\n  ENV.get(\"KEX_TEST_ENV_VAR\", \"fallback\")\nend\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("hello"));
            unsetenv("KEX_TEST_ENV_VAR");
        });

        it("ENV is a real Map, usable with generic Map ops", []() {
            setenv("KEX_TEST_ENV_VAR", "hello", 1);
            auto result = run("main do\n  ENV.has?(\"KEX_TEST_ENV_VAR\")\nend\n");
            assertTrue(std::get<BoolValue>(result->data).value);
            unsetenv("KEX_TEST_ENV_VAR");
        });
    });

    describe("Interpreter — Map", []() {
        it("get returns Just(value) when present", []() {
            auto result = run("main do\n  { \"a\": 1 }.get(\"a\")\nend\n");
            auto& var = std::get<VariantValue>(result->data);
            assertEqual(var.tag, std::string("Just"));
            assertEqual(std::get<IntValue>(var.args.at(0)->data).value, int64_t(1));
        });

        it("get returns None when missing and no default given", []() {
            auto result = run("main do\n  { \"a\": 1 }.get(\"b\")\nend\n");
            assertTrue(result->isNone());
        });

        it("get(name, default) returns the default when missing (regression)", []() {
            auto result = run("main do\n  { \"a\": 1 }.get(\"b\", 99)\nend\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(99));
        });

        it("get(name, default) returns the real value when present", []() {
            auto result = run("main do\n  { \"a\": 1 }.get(\"a\", 99)\nend\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(1));
        });

        it("put adds a new key", []() {
            auto result = run("main do\n  { \"a\": 1 }.put(\"b\", 2).get(\"b\", 0)\nend\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(2));
        });

        it("put replaces an existing key", []() {
            auto result = run("main do\n  { \"a\": 1 }.put(\"a\", 5).get(\"a\", 0)\nend\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(5));
        });

        it("delete removes a key", []() {
            auto result = run("main do\n  { \"a\": 1, \"b\": 2 }.delete(\"a\").has?(\"a\")\nend\n");
            assertFalse(std::get<BoolValue>(result->data).value);
        });

        it("has? reflects presence", []() {
            auto result = run("main do\n  { \"a\": 1 }.has?(\"a\")\nend\n");
            assertTrue(std::get<BoolValue>(result->data).value);
        });

        it("keys and values", []() {
            auto keysResult = run("main do\n  { \"a\": 1, \"b\": 2 }.keys\nend\n");
            auto& keys = std::get<ListValue>(keysResult->data);
            assertEqual(keys.elements.size(), size_t(2));

            auto valuesResult = run("main do\n  { \"a\": 1, \"b\": 2 }.values\nend\n");
            auto& values = std::get<ListValue>(valuesResult->data);
            assertEqual(values.elements.size(), size_t(2));
        });

        it("each yields (key, value) pairs (regression)", []() {
            // Regression test: Map.each used to be a silent no-op — `each`
            // only handled List/Range via getElements(), never Map.
            auto output = runOutput(
                "main do\n"
                "  { \"a\": 1 }.each do |key, value|\n"
                "    IO.printLine(\"${key}=${value}\")\n"
                "  end\n"
                "end\n");
            assertEqual(output, std::string("a=1\n"));
        });

        it("let { \"key\": renamed } = map binds the rename target (regression)", []() {
            // Regression test: destructuring with a rename (`{ "key": x }`)
            // used to bind a variable literally named after the map KEY
            // ("key") instead of the rename target ("x") — field.pattern
            // (the rename) was parsed but ignored at eval time.
            auto result =
                run("main do\n"
                    "  let ages = { \"alice\": 30, \"bob\": 25 }\n"
                    "  let { \"alice\": a, \"bob\": b } = ages\n"
                    "  a + b\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(55));
        });
    });

    describe("Interpreter — String at", []() {
        it("returns the Char at an index, wrapped in Just", []() {
            // at/get are the partial forms: `Char?`, like Map.get. `or` is
            // what unwraps one here.
            auto result = run("main do\n  \"hello\".at(1).or('?')\nend\n");
            assertEqual(std::get<CharValue>(result->data).value, U'e');
        });

        it("returns None out of range", []() {
            auto result = run("main do\n  \"hi\".at(5)\nend\n");
            assertTrue(result->isNone());
        });

        it("Char is its own type, not a 1-char String", []() {
            auto result = run("main do\n  \"hello\".at(1).or('?') == \"e\"\nend\n");
            assertFalse(std::get<BoolValue>(result->data).value);
        });

        it("and [Char] is its own type too, not a String", []() {
            auto result = run("main do\n  ['h', 'i'] == \"hi\"\nend\n");
            assertFalse(std::get<BoolValue>(result->data).value);
        });

        it("converts between String and [Char] with chars/join", []() {
            auto toChars = run("main do\n  \"hi\".chars == ['h', 'i']\nend\n");
            assertTrue(std::get<BoolValue>(toChars->data).value);
            auto back = run("main do\n  ['h', 'i'].join(\"\") == \"hi\"\nend\n");
            assertTrue(std::get<BoolValue>(back->data).value);
        });
    });

    describe("Interpreter — Streams", []() {
        it("does not expose private intrinsics as ordinary namespace functions", []() {
            const std::vector<std::pair<std::string, std::string>> cases = {
                // Qualified: the error names WHERE the lookup happened, so
                // this also asserts the name was not found in that namespace
                // rather than merely absent globally.
                {"FS.file(\"private.txt\", \"hidden\")", "FS.file"},
                {"List.foldLeft([1, 2], 0, { |acc, n| acc + n })", "List.foldLeft"},
                {"Map.getWithDefault({\"a\": 1}, \"a\", 0)", "Map.getWithDefault"},
                {"Char.is_digit('1')", "Char.is_digit"},
                {"Stream.generate(0, { |n| n + 1 })", "Stream.generate"},
                {"IO.ioMockStart()", "IO.ioMockStart"},
            };

            for (const auto& [expression, name] : cases) {
                bool threw = false;
                try {
                    run("main do\n  " + expression + "\nend\n");
                } catch (const RuntimeError& error) {
                    threw = true;
                    assertTrue(
                        std::string(error.what()).find("undefined function: " + name) !=
                            std::string::npos,
                        error.what());
                }
                assertTrue(threw, "private intrinsic should not be publicly callable: " + name);
            }
        });

        it("keeps List and Stream intrinsic identities distinct", []() {
            auto result =
                run("main do\n"
                    "  let tail = Kex.Intrinsic.List.drop([1, 2, 3], 1)\n"
                    "  let stream = Stream.from(1) { |n| n + 1 }\n"
                    "  let shifted = Kex.Intrinsic.Stream.drop(stream, 2)\n"
                    "  let values = Kex.Intrinsic.Stream.take(shifted, 2)\n"
                    "  (tail, values)\n"
                    "end\n");
            assertEqual(result->toString(), std::string("([2, 3], [3, 4])"));
        });

        it("creates sequence and takes elements", []() {
            auto result =
                run("main do\n"
                    "  let naturals = Stream.from(0) { |n| n + 1 }\n"
                    "  naturals.take(5)\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(5));
            assertEqual(std::get<IntValue>(list.elements[0]->data).value, int64_t(0));
            assertEqual(std::get<IntValue>(list.elements[4]->data).value, int64_t(4));
        });

        it("drops elements from stream", []() {
            auto result =
                run("main do\n"
                    "  let naturals = Stream.from(0) { |n| n + 1 }\n"
                    "  naturals.drop(5).take(3)\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(3));
            assertEqual(std::get<IntValue>(list.elements[0]->data).value, int64_t(5));
            assertEqual(std::get<IntValue>(list.elements[2]->data).value, int64_t(7));
        });

        it("lazily maps a stream", []() {
            auto result =
                run("main do\n"
                    "  let squares = Stream.from(1) { |n| n + 1 }\n"
                    "    .map { |n| n * n }\n"
                    "  squares.take(5)\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(std::get<IntValue>(list.elements[0]->data).value, int64_t(1));
            assertEqual(std::get<IntValue>(list.elements[1]->data).value, int64_t(4));
            assertEqual(std::get<IntValue>(list.elements[2]->data).value, int64_t(9));
            assertEqual(std::get<IntValue>(list.elements[3]->data).value, int64_t(16));
            assertEqual(std::get<IntValue>(list.elements[4]->data).value, int64_t(25));
        });

        it("lazily filters a stream", []() {
            auto result =
                run("let even?(n: Int) = n.modulo(2) == 0\n"
                    "main do\n"
                    "  let evens = Stream.from(1) { |n| n + 1 }\n"
                    "    .filter(~even?)\n"
                    "  evens.take(5)\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(std::get<IntValue>(list.elements[0]->data).value, int64_t(2));
            assertEqual(std::get<IntValue>(list.elements[1]->data).value, int64_t(4));
            assertEqual(std::get<IntValue>(list.elements[2]->data).value, int64_t(6));
            assertEqual(std::get<IntValue>(list.elements[3]->data).value, int64_t(8));
            assertEqual(std::get<IntValue>(list.elements[4]->data).value, int64_t(10));
        });

        it("chains map and filter lazily", []() {
            auto result =
                run("let even?(n: Int) = n.modulo(2) == 0\n"
                    "main do\n"
                    "  let evenSquares = Stream.from(1) { |n| n + 1 }\n"
                    "    .map { |n| n * n }\n"
                    "    .filter(~even?)\n"
                    "  evenSquares.take(4)\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(std::get<IntValue>(list.elements[0]->data).value, int64_t(4));
            assertEqual(std::get<IntValue>(list.elements[1]->data).value, int64_t(16));
            assertEqual(std::get<IntValue>(list.elements[2]->data).value, int64_t(36));
            assertEqual(std::get<IntValue>(list.elements[3]->data).value, int64_t(64));
        });

        it("computes primes via lazy filter", []() {
            auto result =
                run("let isPrime?(n: Int) do\n"
                    "  if n < 2\n"
                    "    return false\n"
                    "  end\n"
                    "  return (2..n - 1).all? { |d| n.modulo(d) != 0 }\n"
                    "end\n"
                    "main do\n"
                    "  let primes = Stream.from(2) { |n| n + 1 }\n"
                    "    .filter(~isPrime?)\n"
                    "  primes.take(10)\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(10));
            assertEqual(std::get<IntValue>(list.elements[0]->data).value, int64_t(2));
            assertEqual(std::get<IntValue>(list.elements[1]->data).value, int64_t(3));
            assertEqual(std::get<IntValue>(list.elements[2]->data).value, int64_t(5));
            assertEqual(std::get<IntValue>(list.elements[3]->data).value, int64_t(7));
            assertEqual(std::get<IntValue>(list.elements[4]->data).value, int64_t(11));
            assertEqual(std::get<IntValue>(list.elements[9]->data).value, int64_t(29));
        });

        it("keeps a filter whose matches are far apart", []() {
            // The index-addressed generator this replaced had to cap how far
            // `filter` would rescan, and reported a stream whose matches were
            // merely sparse as ENDED — `take(5)` here answered three elements.
            auto result =
                run("main do\n"
                    "  Stream.from(0) { |n| n + 1 }\n"
                    "    .filter { |n| n.modulo(1000) == 0 }\n"
                    "    .take(5)\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(5));
            assertEqual(std::get<IntValue>(list.elements[4]->data).value, int64_t(4000));
        });

        it("computes each element once however often it is walked", []() {
            // Memoised cells: the step function runs once per element, not once
            // per element per access. Under the old generator this counted
            // ~5000 steps rather than 100.
            auto result =
                run("main do\n"
                    "  var steps = 0\n"
                    "  let s = Stream.from(0) do |n|\n"
                    "    steps = steps + 1\n"
                    "    n + 1\n"
                    "  end\n"
                    "  s.take(100)\n"
                    "  s.take(100)\n"
                    "  steps\n"
                    "end\n");
            // 99 steps to reach the 100th element, and nothing on the second walk.
            assertEqual(std::get<IntValue>(result->data).value, int64_t(99));
        });

        it("shares forced elements between a stream and its drop", []() {
            auto result =
                run("main do\n"
                    "  let s = Stream.from(0) { |n| n + 1 }\n"
                    "  let rest = s.drop(3)\n"
                    "  s.take(2) + rest.take(2)\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(4));
            assertEqual(std::get<IntValue>(list.elements[0]->data).value, int64_t(0));
            assertEqual(std::get<IntValue>(list.elements[2]->data).value, int64_t(3));
            assertEqual(std::get<IntValue>(list.elements[3]->data).value, int64_t(4));
        });

        it("walks a long stream without overflowing the stack", []() {
            // A memoised chain is a linked list, so releasing one by recursion
            // would die on a stream of any real length.
            auto result =
                run("main do\n"
                    "  Stream.from(0) { |n| n + 1 }.take(50000).count\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(50000));
        });
    });

    describe("Interpreter — Feeds", []() {
        it("consumes as it is read", []() {
            auto result =
                run("main do\n"
                    "  let f = Feed.Elements([1, 2, 3, 4])\n"
                    "  f.take(2) + f.take(2) + f.take(2)\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data);
            // Two windows and then nothing — not the same window three times.
            assertEqual(list.elements.size(), size_t(4));
            assertEqual(std::get<IntValue>(list.elements[0]->data).value, int64_t(1));
            assertEqual(std::get<IntValue>(list.elements[2]->data).value, int64_t(3));
        });

        it("reports itself spent once the source runs out", []() {
            auto result =
                run("main do\n"
                    "  let f = Feed.Elements([1])\n"
                    "  f.items\n"
                    "  f.spent?\n"
                    "end\n");
            assertEqual(std::get<BoolValue>(result->data).value, true);
        });

        it("draws map and filter from the same cursor", []() {
            // A mapped feed is not a second cursor over the same source:
            // reading through the map consumes the receiver too.
            auto result =
                run("main do\n"
                    "  let f = Feed.Elements([1, 2, 3, 4])\n"
                    "  let doubled = f.map { |n| n * 2 }\n"
                    "  doubled.take(2) + f.take(2)\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(4));
            assertEqual(std::get<IntValue>(list.elements[0]->data).value, int64_t(2));
            assertEqual(std::get<IntValue>(list.elements[1]->data).value, int64_t(4));
            assertEqual(std::get<IntValue>(list.elements[2]->data).value, int64_t(3));
        });

        it("becomes a replayable stream with toStream", []() {
            auto result =
                run("using Stream\n"
                    "main do\n"
                    "  let s = Feed.Elements([1, 2, 3]).toStream\n"
                    "  s.take(2) + s.take(2)\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(4));
            assertEqual(std::get<IntValue>(list.elements[0]->data).value, int64_t(1));
            assertEqual(std::get<IntValue>(list.elements[2]->data).value, int64_t(1));
        });

        it("walks a stream once without holding its start", []() {
            auto result =
                run("main do\n"
                    "  let f = Stream.from(1) { |n| n + 1 }.toFeed\n"
                    "  f.take(2) + f.take(2)\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(4));
            assertEqual(std::get<IntValue>(list.elements[0]->data).value, int64_t(1));
            assertEqual(std::get<IntValue>(list.elements[2]->data).value, int64_t(3));
        });

        it("answers None past the end", []() {
            auto result =
                run("main do\n"
                    "  let f = Feed.Elements([1])\n"
                    "  f.pull\n"
                    "  f.pull\n"
                    "end\n");
            assertEqual(result->isNone(), true);
        });
    });

    describe("Interpreter — Ranges", []() {
        it("maps over range", []() {
            auto result =
                run("main do\n"
                    "  (1..5).map { |x| x * x }\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(5));
            assertEqual(std::get<IntValue>(list.elements[0]->data).value, int64_t(1));
            assertEqual(std::get<IntValue>(list.elements[4]->data).value, int64_t(25));
        });

        it("filters range", []() {
            auto result =
                run("main do\n"
                    "  (1..10).filter { |x| x.modulo(2) == 0 }\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(5));
            assertEqual(std::get<IntValue>(list.elements[0]->data).value, int64_t(2));
            assertEqual(std::get<IntValue>(list.elements[4]->data).value, int64_t(10));
        });

        it("reduces range", []() {
            auto result =
                run("main do\n"
                    "  (1..100).reduce(0) { |acc, x| acc + x }\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(5050));
        });

        it("sums range", []() {
            auto result = run("main do\n  (1..10).sum\nend\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(55));
        });

        it("converts range to list", []() {
            auto result = run("main do\n  (1..5).to(List)\nend\n");
            auto& converted = std::get<VariantValue>(result->data);
            assertEqual(converted.tag, std::string("Just"));
            auto& list = std::get<ListValue>(converted.args[0]->data);
            assertEqual(list.elements.size(), size_t(5));
        });

        it("returns Optional from universal conversions", []() {
            auto success = run("main do\n  \"42\".to(Integer)\nend\n");
            auto& just = std::get<VariantValue>(success->data);
            assertEqual(just.tag, std::string("Just"));
            assertEqual(std::get<IntValue>(just.args[0]->data).value, int64_t(42));

            auto failure = run("main do\n  \"42x\".to(Integer)\nend\n");
            assertTrue(failure->isNone());
        });

        it("collects Just results, dropping None", []() {
            auto result =
                run("main do\n"
                    "  [1, 2, 3, 4].filterMap { |n| n.even? then Just(n * 10) else None }\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(2));
            assertEqual(std::get<IntValue>(list.elements[0]->data).value, int64_t(20));
            assertEqual(std::get<IntValue>(list.elements[1]->data).value, int64_t(40));
        });

        it("supports function chains inside shorthand lambdas", []() {
            auto result =
                run("main do\n"
                    "  (1..3).items.map(&.to(String).or(\"\"))\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(std::get<StringValue>(list.elements[0]->data).value, std::string("1"));
            assertEqual(std::get<StringValue>(list.elements[2]->data).value, std::string("3"));
        });

        it("collects over a range via Enumerable", []() {
            auto result =
                run("main do\n"
                    "  (1..5).filterMap { |n| n.modulo(2) == 0 then Just(n * n) else None }\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data);
            assertEqual(list.elements.size(), size_t(2));
            assertEqual(std::get<IntValue>(list.elements[0]->data).value, int64_t(4));
            assertEqual(std::get<IntValue>(list.elements[1]->data).value, int64_t(16));
        });
    });

    describe("Interpreter — Integer#times", []() {
        it("runs an arg-less block n times", []() {
            auto output = runOutput(
                "main do\n"
                "  3.times do\n"
                "    IO.printLine(\"hi\")\n"
                "  end\n"
                "end\n");
            assertEqual(output, std::string("hi\nhi\nhi\n"));
        });

        it("still passes the index to a one-parameter block", []() {
            auto output = runOutput(
                "main do\n"
                "  3.times do |i|\n"
                "    IO.printLine(i)\n"
                "  end\n"
                "end\n");
            assertEqual(output, std::string("0\n1\n2\n"));
        });
    });

    describe("Interpreter — top-level value binding scope", []() {
        it("top-level `let x = expr` is visible in subsequent top-level bindings", []() {
            // Regression: before the parser+evaluator fix each top-level `let`
            // wrapped in a scoped MainBlock, so `y` couldn't see `x`.
            auto result =
                run("let x = 10\n"
                    "let y = x * 3\n"
                    "main do\n"
                    "  y\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(30));
        });

        it("top-level `let` binding a list is accessible by name", []() {
            auto result =
                run("let items = [1, 2, 3]\n"
                    "main do\n"
                    "  items.count\n"
                    "end\n");
            assertEqual(std::get<IntValue>(result->data).value, int64_t(3));
        });
    });

    describe("Interpreter — Traits and Comparable", []() {
        it("trait default function is callable", []() {
            auto result =
                run("trait Describable do\n"
                    "  describe : () -> String\n"
                    "  let shout = this.describe.upperCase\n"
                    "end\n"
                    "record Dog do name : String end\n"
                    "make Dog, implement: Describable do\n"
                    "  let describe = \"Dog: \" + @name\n"
                    "end\n"
                    "main do Dog { name: \"rex\" }.shout end\n");
            assertEqual(std::get<StringValue>(result->data).value, std::string("DOG: REX"));
        });

        it("inherits all trait defaults when registering them grows the function table", []() {
            std::string source = "trait ManyDefaults do\n";
            for (int i = 0; i < 64; ++i) {
                source += "  let value" + std::to_string(i) + " = " + std::to_string(i) + "\n";
            }
            source += "end\n"
                      "record DefaultTarget do end\n"
                      "make DefaultTarget, implement: ManyDefaults do end\n"
                      "main do DefaultTarget {}.value63 end\n";

            auto result = run(source);
            assertEqual(std::get<IntValue>(result->data).value, int64_t(63));
        });

        it("repeats Monoid values through the default function", []() {
            auto text = run("main do \"ha\".repeat(3) end\n");
            assertEqual(std::get<StringValue>(text->data).value, std::string("hahaha"));

            auto items = run("main do [1, 2].repeat(2) end\n");
            const auto& list = std::get<ListValue>(items->data);
            assertEqual(list.elements.size(), size_t(4));
            assertEqual(std::get<IntValue>(list.elements[0]->data).value, int64_t(1));
            assertEqual(std::get<IntValue>(list.elements[1]->data).value, int64_t(2));
            assertEqual(std::get<IntValue>(list.elements[2]->data).value, int64_t(1));
            assertEqual(std::get<IntValue>(list.elements[3]->data).value, int64_t(2));

            auto number = run("main do 3.repeat(4) end\n");
            assertEqual(std::get<IntValue>(number->data).value, int64_t(12));
        });

        it("returns identity for zero repetitions", []() {
            auto text = run("main do \"ha\".repeat(0) end\n");
            assertEqual(std::get<StringValue>(text->data).value, std::string(""));

            auto items = run("main do [1, 2].repeat(0) end\n");
            assertTrue(std::get<ListValue>(items->data).elements.empty());

            auto number = run("main do 3.repeat(0) end\n");
            assertEqual(std::get<IntValue>(number->data).value, int64_t(0));
        });

        it("Less/Equal/Greater are stdlib builtins", []() {
            auto result = run("main do Less end\n");
            assertEqual(std::get<VariantValue>(result->data).tag, std::string("Less"));
        });

        it("sort uses Comparable.compare for user records", []() {
            auto result =
                run("trait Comparable do\n"
                    "  compare : This -> Comparison\n"
                    "end\n"
                    "record Box do n : Integer end\n"
                    "make Box, implement: Comparable do\n"
                    "  let compare(other) do\n"
                    "    if @n < other.n then Less\n"
                    "    elif @n > other.n then Greater\n"
                    "    else Equal\n"
                    "    end\n"
                    "  end\n"
                    "end\n"
                    "main do\n"
                    "  let sorted = [Box { n: 3 }, Box { n: 1 }, Box { n: 2 }].sort\n"
                    "  sorted.map { |b| b.n }\n"
                    "end\n");
            auto& list = std::get<ListValue>(result->data).elements;
            assertEqual(std::get<IntValue>(list[0]->data).value, int64_t(1));
            assertEqual(std::get<IntValue>(list[1]->data).value, int64_t(2));
            assertEqual(std::get<IntValue>(list[2]->data).value, int64_t(3));
        });

        it("sort with custom comparator (2-arg form)", []() {
            auto result = run("main do [3, 1, 4, 1, 5].sort { |a, b| b.compare(a) } end\n");
            auto& list = std::get<ListValue>(result->data).elements;
            assertEqual(std::get<IntValue>(list[0]->data).value, int64_t(5));
            assertEqual(std::get<IntValue>(list[1]->data).value, int64_t(4));
        });
    });

    describe("Interpreter — Processes (fiber-based scheduler, phase 1)", []() {
        it("plain send preserves a raw two-tuple", []() {
            auto out = runOutput(
                "main do\n"
                "  let parent = Process.self\n"
                "  spawn do parent.send((:raw, 7)) end\n"
                "  receive do\n"
                "    (:raw, n) => IO.printLine(n)\n"
                "  end\n"
                "end\n");
            assertEqual(out, std::string("7\n"));
        });

        it("spawn/send/receive round trip", []() {
            auto out = runOutput(
                "foul pingServer do\n"
                "  spawn do\n"
                "    loop do\n"
                "      receive do |sender|\n"
                "        :ping => sender.send(:pong)\n"
                "      end\n"
                "    end\n"
                "  end\n"
                "end\n"
                "main do\n"
                "  let server = pingServer()\n"
                "  server.sendFrom(:ping)\n"
                "  receive do\n"
                "    :pong => IO.printLine(\"pong\")\n"
                "  end\n"
                "end\n");
            assertEqual(out, std::string("pong\n"));
        });

        it("selective receive skips non-matching messages already in the mailbox", []() {
            // Sends (:a, ...) then (:b, ...) then (:c, ...); the receiver
            // only has a clause for :b — proves it scans past the
            // already-arrived :a rather than only ever checking the first
            // queued message.
            auto out = runOutput(
                "foul echoer do\n"
                "  spawn do\n"
                "    receive do\n"
                "      (:b, sender) => sender.send(:got_b)\n"
                "    end\n"
                "  end\n"
                "end\n"
                "main do\n"
                "  let p = echoer()\n"
                "  p.send((:a, Process.self))\n"
                "  p.send((:b, Process.self))\n"
                "  p.send((:c, Process.self))\n"
                "  receive do\n"
                "    :got_b => IO.printLine(\"selective\")\n"
                "  end\n"
                "end\n");
            assertEqual(out, std::string("selective\n"));
        });

        it("Process.self differs between spawner and spawned process", []() {
            auto out = runOutput(
                "main do\n"
                "  let parent = Process.self\n"
                "  let child = spawn do\n"
                "    parent.send((:ready, Process.self))\n"
                "  end\n"
                "  receive do\n"
                "    (:ready, childSelf) => IO.printLine((parent == "
                "childSelf).to(String).or(\"\"))\n"
                "  end\n"
                "end\n");
            assertEqual(out, std::string("false\n"));
        });

        it("two processes with same-named top-level lets in their spawn bodies don't "
           "cross-contaminate",
           []() {
               auto out = runOutput(
                   "main do\n"
                   "  let parent = Process.self\n"
                   "  spawn do\n"
                   "    let n = 1\n"
                   "    parent.send(n)\n"
                   "  end\n"
                   "  spawn do\n"
                   "    let n = 2\n"
                   "    parent.send(n)\n"
                   "  end\n"
                   "  receive do\n"
                   "    n => receive do\n"
                   "      m => IO.printLine((n + m).to(String).or(\"\"))\n"
                   "    end\n"
                   "  end\n"
                   "end\n");
               // Order between the two spawned processes isn't guaranteed, but
               // if either process's `n` leaked into the other's environment
               // (the m_env-swap bug this test exists to catch), the sum would
               // come out wrong (e.g. 2+2 or 1+1 instead of 1+2).
               assertEqual(out, std::string("3\n"));
           });

        it("a process spawned on one execute() call is reachable from a later call on the same "
           "Evaluator",
           []() {
               // Mirrors REPL usage: `let pid = spawn do ... end` on one line,
               // then `pid.send(...)` on a later line — the Scheduler must
               // persist across execute() calls, not be torn down between
               // them, so a still-alive (blocked-in-receive) process from an
               // earlier call keeps working on a later one.
               Evaluator evaluator;
               // Kept alive for the whole test, matching how main.cxx's REPL
               // mode keeps every line's Program alive forever (`new`, never
               // deleted) — spawn captures a raw pointer into the AST (same
               // convention LambdaValue::body already uses), so a process
               // still blocked in `receive` after execute() returns needs its
               // originating Program to outlive it.
               std::vector<ast::Program> keepAlive;

               auto runOnEvaluator = [&](const std::string& source) {
                   Lexer lexer(source);
                   auto tokens = lexer.tokenizeAll();
                   Parser parser(std::move(tokens));
                   keepAlive.push_back(parser.parseProgram());
                   evaluator.execute(keepAlive.back());
               };

               // Top-level `let` (no `main` wrapper), matching the REPL's
               // actual line-by-line shape — top-level `var` isn't a
               // supported construct today, unrelated to this test's concern.
               runOnEvaluator(
                   "let storedPid = spawn do\n"
                   "  receive do\n"
                   "    (:ping, sender) => sender.send(:pong)\n"
                   "  end\n"
                   "end\n");
               runOnEvaluator(
                   "main do\n"
                   "  storedPid.send((:ping, Process.self))\n"
                   "  receive do\n"
                   "    :pong => IO.printLine(\"cross-call\")\n"
                   "  end\n"
                   "end\n");
               assertEqual(evaluator.output(), std::string("cross-call\n"));
           });
    });

    describe("Interpreter — Processes (phase 2: receive timeout/after)", []() {
        it("fires `after` when nothing arrives before the deadline", []() {
            auto out = runOutput(
                "main do\n"
                "  receive do\n"
                "    _ => IO.printLine(\"unexpected\")\n"
                "  after timeout: 20\n"
                "    IO.printLine(\"timed out\")\n"
                "  end\n"
                "end\n");
            assertEqual(out, std::string("timed out\n"));
        });

        it("does not fire `after` when a matching message arrives first", []() {
            auto out = runOutput(
                "main do\n"
                "  let parent = Process.self\n"
                "  let child = spawn do\n"
                "    receive do\n"
                "      :go => parent.send(:early)\n"
                "    end\n"
                "  end\n"
                "  child.send(:go)\n"
                "  receive do\n"
                "    :early => IO.printLine(\"got it early\")\n"
                "  after timeout: 5000\n"
                "    IO.printLine(\"should not time out\")\n"
                "  end\n"
                "end\n");
            assertEqual(out, std::string("got it early\n"));
        });

        it("a stale timeout from an earlier receive doesn't leak into a later one", []() {
            // The first receive gets its message almost immediately, well
            // before its own long deadline. That deadline is still sitting
            // in the scheduler's timeout table, unfired, when the second
            // (short-timeout) receive starts — it must not be mistaken for
            // the second receive's own deadline (the waitGeneration guard
            // in blockingReceive exists specifically for this).
            auto out = runOutput(
                "main do\n"
                "  let parent = Process.self\n"
                "  let child = spawn do\n"
                "    receive do\n"
                "      :go => parent.send(:early)\n"
                "    end\n"
                "  end\n"
                "  child.send(:go)\n"
                "  receive do\n"
                "    :early => IO.printLine(\"first: got it\")\n"
                "  after timeout: 5000\n"
                "    IO.printLine(\"first: should not happen\")\n"
                "  end\n"
                "  receive do\n"
                "    _ => IO.printLine(\"second: unexpected message\")\n"
                "  after timeout: 20\n"
                "    IO.printLine(\"second: correctly timed out\")\n"
                "  end\n"
                "end\n");
            assertEqual(out, std::string("first: got it\nsecond: correctly timed out\n"));
        });
    });

    describe("Interpreter — Processes (phase 3: link/unlink/alive?)", []() {
        it("alive?() is true while blocked in receive, false once the process finishes", []() {
            auto out = runOutput(
                "main do\n"
                "  let parent = Process.self\n"
                "  let child = spawn do\n"
                "    receive do\n"
                "      :go => parent.send(:done)\n"
                "    end\n"
                "  end\n"
                "  IO.printLine(\"before: \" + child.alive?().to(String).or(\"\"))\n"
                "  child.send(:go)\n"
                "  receive do\n"
                "    :done => IO.printLine(\"got done\")\n"
                "  end\n"
                "  # Give the child's own fiber a turn to actually finish —\n"
                "  # it sent :done and returned in the same reduction, so by\n"
                "  # the time we've been woken and resumed, it's already run\n"
                "  # to completion.\n"
                "  IO.printLine(\"after: \" + child.alive?().to(String).or(\"\"))\n"
                "end\n");
            assertEqual(out, std::string("before: true\ngot done\nafter: false\n"));
        });

        it("link() is passive bookkeeping — a linked partner exiting does not kill the other "
           "process",
           []() {
               // Deliberately NOT BEAM's link model: this asserts the
               // absence of cascading kill, since it'd be
               // an easy regression to accidentally reintroduce later.
               auto out = runOutput(
                   "main do\n"
                   "  let parent = Process.self\n"
                   "  let child = spawn do\n"
                   "    receive do\n"
                   "      :go => IO.printLine(\"child exiting\")\n"
                   "    end\n"
                   "  end\n"
                   "  child.link()\n"
                   "  child.send(:go)\n"
                   "  receive do\n"
                   "    _ => IO.printLine(\"unexpected\")\n"
                   "  after timeout: 20\n"
                   "    IO.printLine(\"parent still alive: \" + "
                   "Process.self.alive?().to(String).or(\"\"))\n"
                   "  end\n"
                   "end\n");
               assertEqual(out, std::string("child exiting\nparent still alive: true\n"));
           });
    });

    describe("Interpreter — Processes (phase 4: Task)", []() {
        it("Task.start/.await(timeout:) returns Ok(result) on success", []() {
            auto out = runOutput(
                "main do\n"
                "  let t = Task.start { 10 + 20 }\n"
                "  match t.await(timeout: 2000) do\n"
                "    Ok(v) => IO.printLine(\"got \" + v.to(String).or(\"\"))\n"
                "    Error(reason) => IO.printLine(\"error \" + reason.to(String).or(\"\"))\n"
                "  end\n"
                "end\n");
            assertEqual(out, std::string("got 30\n"));
        });

        it("await(timeout:) returns Error(:timeout) if the task never replies in time", []() {
            auto out = runOutput(
                "main do\n"
                "  let t = Task.start {\n"
                "    receive do\n"
                "      :never => 1\n"
                "    end\n"
                "  }\n"
                "  match t.await(timeout: 20) do\n"
                "    Ok(v) => IO.printLine(\"got \" + v.to(String).or(\"\"))\n"
                "    Error(reason) => IO.printLine(\"error \" + reason.to(String).or(\"\"))\n"
                "  end\n"
                "end\n");
            // An atom converts to its name (kexhq/kex#92): `:timeout` is
            // "timeout", the inverse of `"timeout".to(Atom)`.
            assertEqual(out, std::string("error timeout\n"));
        });

        it("Task.awaitAll awaits multiple tasks in order, each as Ok(result)", []() {
            auto out = runOutput(
                "main do\n"
                "  let t1 = Task.start { 1 + 1 }\n"
                "  let t2 = Task.start { 2 + 2 }\n"
                "  let results = Task.awaitAll([t1, t2])\n"
                "  results.each { |r|\n"
                "    match r do\n"
                "      Ok(v) => IO.printLine(\"got \" + v.to(String).or(\"\"))\n"
                "      Error(reason) => IO.printLine(\"error \" + reason.to(String).or(\"\"))\n"
                "    end\n"
                "  }\n"
                "end\n");
            assertEqual(out, std::string("got 2\ngot 4\n"));
        });
    });

    describe(
        "Interpreter — Processes (regressions: bugs found while implementing the scheduler)", []() {
            it("a runtime error at top level still propagates, not silently swallowed by the "
               "process wrapper",
               []() {
                   // Wrapping the top-level program in a process's fiber (see
                   // Scheduler::runToCompletion) needs a catch(...) to turn an
                   // uncaught Kex-level error into that process's exit value — an
                   // earlier version of this let the error vanish entirely
                   // instead of reaching Evaluator::execute()'s caller, because
                   // the fiber's outer catch(...) discarded it rather than
                   // propagating it back out. Would have silently swallowed
                   // every runtime error in top-level code, not just
                   // process-related code.
                   try {
                       run("main do\n  undefinedFunctionCall()\nend\n");
                       assertTrue(false, "expected an exception");
                   } catch (const std::exception& e) {
                       std::string msg = e.what();
                       assertTrue(msg.find("undefined function") != std::string::npos, msg);
                   }
               });

            it("destroying a still-suspended process doesn't corrupt later, unrelated process "
               "operations",
               []() {
                   // Boost.Context resumes a still-suspended fiber one last time
                   // (to throw forced_unwind) when its Evaluator/Scheduler is
                   // destroyed — a generic catch(...) around a spawned process's
                   // entry function swallows that internal exception instead of
                   // letting it propagate, corrupting Boost.Context's state for
                   // every subsequent, unrelated fiber operation. First block
                   // spawns a process that never finishes (blocked in receive
                   // forever, same shape as examples/beam/proc_ping.kex's server
                   // loop) and lets its Evaluator be destroyed while still
                   // suspended; the second block proves a completely fresh,
                   // unrelated process round trip still works afterward.
                   {
                       auto out = runOutput(
                           "main do\n"
                           "  spawn do\n"
                           "    receive do\n"
                           "      :never => IO.printLine(\"unreachable\")\n"
                           "    end\n"
                           "  end\n"
                           "  IO.printLine(\"main done, child left suspended\")\n"
                           "end\n");
                       assertEqual(out, std::string("main done, child left suspended\n"));
                   }
                   auto out2 = runOutput(
                       "main do\n"
                       "  let parent = Process.self\n"
                       "  spawn do\n"
                       "    parent.send(:ok)\n"
                       "  end\n"
                       "  receive do\n"
                       "    :ok => IO.printLine(\"still works\")\n"
                       "  end\n"
                       "end\n");
                   assertEqual(out2, std::string("still works\n"));
               });

            it("a server process handling multiple round trips, interleaved with the caller, "
               "doesn't corrupt fiber state",
               []() {
                   // A single thread_local "which continuation does
                   // yieldToScheduler() resume" slot was only ever set once, when
                   // a fiber first started — resuming the SAME fiber a second
                   // time (after some OTHER fiber had run in between and
                   // repointed that global slot at itself) read a stale pointer
                   // into a different, unrelated, currently-suspended fiber's own
                   // stack. Boost.Context caught it as an assertion failure
                   // rather than silently corrupting memory, which is how this
                   // was found. Two fibers each yielding more than once,
                   // interleaved, is the minimal repro — a ping server handling
                   // more than one round trip.
                   auto out = runOutput(
                       "foul pingServer do\n"
                       "  spawn do\n"
                       "    loop do\n"
                       "      receive do |sender|\n"
                       "        :ping => sender.send(:pong)\n"
                       "      end\n"
                       "    end\n"
                       "  end\n"
                       "end\n"
                       "main do\n"
                       "  let server = pingServer()\n"
                       "  server.sendFrom(:ping)\n"
                       "  receive do :pong => IO.printLine(\"pong1\") end\n"
                       "  server.sendFrom(:ping)\n"
                       "  receive do :pong => IO.printLine(\"pong2\") end\n"
                       "  server.sendFrom(:ping)\n"
                       "  receive do :pong => IO.printLine(\"pong3\") end\n"
                       "end\n");
                   assertEqual(out, std::string("pong1\npong2\npong3\n"));
               });
        });

    describe("Interpreter — Processes (phase 5: Supervisor, :only_crashed only)", []() {
        it("Supervisor.start(restart: :only_crashed) starts each worker and returns "
           "Ok(supervisorPid)",
           []() {
               auto out = runOutput(
                   "foul startWorker do\n"
                   "  spawn do\n"
                   "    receive do\n"
                   "      :never => 1\n"
                   "    end\n"
                   "  end\n"
                   "end\n"
                   "main do\n"
                   "  let result = Supervisor.start(restart: :only_crashed,\n"
                   "    [Supervisor.worker { startWorker() }])\n"
                   "  match result do\n"
                   "    Ok(pid) => IO.printLine(\"started\")\n"
                   "    Error(reason) => IO.printLine(\"error: \" + reason.to(String).or(\"\"))\n"
                   "  end\n"
                   "end\n");
               assertEqual(out, std::string("started\n"));
           });

        it("respawns a worker that finishes, with a different pid, matching :only_crashed "
           "(one_for_one)",
           []() {
               auto out = runOutput(
                   "foul startWorker(parent) do\n"
                   "  spawn do\n"
                   "    parent.send((:worker_started, Process.self))\n"
                   "    receive do\n"
                   "      :die => IO.printLine(\"worker dying\")\n"
                   "    end\n"
                   "  end\n"
                   "end\n"
                   "main do\n"
                   "  let parent = Process.self\n"
                   "  Supervisor.start(restart: :only_crashed,\n"
                   "    [Supervisor.worker { startWorker(parent) }])\n"
                   "  receive do\n"
                   "    (:worker_started, pid1) => do\n"
                   "      pid1.send(:die)\n"
                   "      receive do\n"
                   "        (:worker_started, pid2) => IO.printLine((pid1 == "
                   "pid2).to(String).or(\"\"))\n"
                   "      after timeout: 500\n"
                   "        IO.printLine(\"no restart\")\n"
                   "      end\n"
                   "    end\n"
                   "  end\n"
                   "end\n");
               assertEqual(out, std::string("worker dying\nfalse\n"));
           });

        it("restart strategies other than :only_crashed return a clear Error, not silently wrong "
           "behavior",
           []() {
               auto out = runOutput(
                   "main do\n"
                   "  let result = Supervisor.start(restart: :all, [])\n"
                   "  match result do\n"
                   "    Ok(_) => IO.printLine(\"unexpected ok\")\n"
                   "    Error(reason) => IO.printLine(\"rejected: \" + "
                   "reason.to(String).or(\"\").contains?(\"only_crashed\").to(String).or(\"\"))\n"
                   "  end\n"
                   "end\n");
               assertEqual(out, std::string("rejected: true\n"));
           });
    });

    // A Kex Float is always finite. Erlang floats cannot represent NaN or
    // Infinity — every operation that would produce one raises badarith — so
    // the walker raises too, or the two backends would silently disagree.
    // Both report the same message; spec/error_math_*.kex check it on each.
    describe("Interpreter — Floats are always finite", []() {
        auto raises = [](const std::string& expr, const std::string& fragment) {
            try {
                run("main do\n  IO.printLine(" + expr + ")\nend\n");
            } catch (const std::exception& error) {
                return std::string(error.what()).find(fragment) != std::string::npos;
            }
            return false;
        };

        it("raises on a domain error instead of returning NaN", [&]() {
            assertTrue(
                raises("Math.sqrt(-1.0)", "Math.sqrt: undefined result (NaN)"),
                "Math.sqrt(-1.0) should raise");
            assertTrue(
                raises("Math.acos(2.0)", "Math.acos: undefined result (NaN)"),
                "Math.acos(2.0) should raise");
        });

        it("raises on overflow instead of returning Infinity", [&]() {
            assertTrue(
                raises("Math.exp(1000.0)", "Math.exp: result overflowed (Infinity)"),
                "Math.exp(1000.0) should raise");
            assertTrue(
                raises("Math.log(0.0)", "Math.log: result overflowed (-Infinity)"),
                "Math.log(0.0) should raise");
        });

        // BEAM rejects `1.0e308 * 10.0` the same way, so plain arithmetic
        // needs the check too — not just the Math intrinsics.
        it("raises when arithmetic overflows", [&]() {
            assertTrue(
                raises("1.0e308 * 10.0", "Float multiplication: result overflowed (Infinity)"),
                "float multiplication overflow should raise");
            assertTrue(
                raises("1.0e308 + 1.0e308", "Float addition: result overflowed (Infinity)"),
                "float addition overflow should raise");
            assertTrue(
                raises("10.0 ^ 400.0", "exponentiation: result overflowed (Infinity)"),
                "exponentiation overflow should raise");
        });

        // A literal too large for a Float (1.0e999) is a lexer error now:
        // tests/lexer_test.cxx.

        it("still computes finite results", [&]() {
            auto out = runOutput(
                "main do\n"
                "  IO.printLine(Math.sqrt(9.0))\n"
                "  IO.printLine(Math.atan2(0.0, 0.0))\n"
                "  IO.printLine(1.0e308 * 0.5)\n"
                "end\n");
            assertEqual(out, std::string("3.0\n0.0\n5.0e307\n"));
        });
    });

    describe("Interpreter — Fibers", []() {
        // Compiled code may address a slot of an aligned frame as
        // `sp | offset`, so a fiber whose stack pointer is not 16-byte
        // aligned writes to the wrong addresses: under wasm, musl's
        // inet_pton wrote `ip[4]` over `ip[0]`. An `alignas(16)` local is
        // only aligned when the stack pointer is. The fibers stay alive so
        // each stack is a fresh allocation, the small allocations between
        // them move where it lands, and every other size is 8 bytes past a
        // multiple of 16: an unaligned buffer or an unaligned top shows.
        it("runs every fiber on a 16-byte aligned stack", []() {
            std::vector<std::unique_ptr<char[]>> nudges;
            std::vector<std::unique_ptr<kex::interpreter::Fiber>> fibers;
            int misaligned = 0;
            for (int i = 0; i < 16; ++i) {
                nudges.push_back(std::make_unique<char[]>(8));
                const std::size_t stackSize = 64 * 1024 + (i % 2) * 8;
                auto probeAddress = std::make_shared<std::uintptr_t>(0);
                fibers.push_back(
                    std::make_unique<kex::interpreter::Fiber>(
                        [probeAddress]() {
                            alignas(16) volatile char probe[16] = {};
                            *probeAddress = reinterpret_cast<std::uintptr_t>(&probe[0]);
                        },
                        stackSize));
                fibers.back()->resume();
                if (*probeAddress % 16 != 0) {
                    ++misaligned;
                }
            }
            assertEqual(misaligned, 0);
        });
    });

    // A list built or taken apart a cons at a time copies nothing
    // (list_elements.hxx): with a copy per cons, it cost time quadratic in its
    // length. What the lists hold is spec/list_shared_tails.kex's to check.
    describe("Interpreter — list conses and tails share one buffer", []() {
        // The list as its elements read, in order: "1 2 3".
        const auto integers = [](const ListElements& list) {
            std::string out;
            for (const auto& element : list) {
                out += (out.empty() ? "" : " ") + element->toString();
            }
            return out;
        };

        it("conses onto the end of a list's own buffer", [integers]() {
            const auto first = ListElements().cons(Value::integer(1));
            auto built = first;
            // A full buffer is copied into one of twice the capacity, so
            // 1000 conses move to a new buffer about log2(1000) times. With a
            // copy per cons it was 1000.
            int copies = 0;
            for (int64_t i = 2; i <= 1000; i++) {
                const auto next = built.cons(Value::integer(i));
                copies += next.sharesBufferWith(built) ? 0 : 1;
                built = next;
            }
            assertEqual(built.size(), size_t{1000});
            assertTrue(
                copies <= 10, "1000 conses copied the list " + std::to_string(copies) + " times");
            assertEqual(built.front()->toString(), std::string("1000"));
            assertEqual(built.back()->toString(), std::string("1"));
            assertEqual(integers(first), std::string("1"));
        });

        it("takes tails, prefixes and suffixes without copying", [integers]() {
            const ListElements list(
                {Value::integer(1), Value::integer(2), Value::integer(3), Value::integer(4)});
            assertTrue(list.drop(1).sharesBufferWith(list), "drop copied");
            assertTrue(list.take(2).sharesBufferWith(list), "take copied");
            assertEqual(integers(list.drop(1)), std::string("2 3 4"));
            assertEqual(integers(list.take(2)), std::string("1 2"));
            assertEqual(integers(list.drop(9)), std::string(""));
            assertEqual(integers(list.drop(1).cons(Value::integer(0))), std::string("0 2 3 4"));
        });

        it("copies a slice under half its buffer, so it frees the rest", [integers]() {
            std::vector<ValuePtr> elements;
            for (int64_t i = 1; i <= 100; i++) {
                elements.push_back(Value::integer(i));
            }
            const ListElements list(std::move(elements));
            assertFalse(list.take(2).sharesBufferWith(list), "a short prefix held the list");
            assertFalse(list.drop(98).sharesBufferWith(list), "a short tail held the list");
            assertTrue(list.drop(50).sharesBufferWith(list), "half a list copied");
            assertEqual(integers(list.take(2)), std::string("1 2"));
            assertEqual(integers(list.drop(98)), std::string("99 100"));
            assertEqual(integers(list.take(60).drop(58)), std::string("59 60"));
        });

        it("concatenates and reverses windows in list order", [integers]() {
            const ListElements list(
                {Value::integer(1), Value::integer(2), Value::integer(3), Value::integer(4)});
            const auto front = list.take(2);
            const auto back = list.drop(2);
            assertEqual(integers(ListElements::concat(back, front)), std::string("3 4 1 2"));
            assertEqual(integers(ListElements::concat(front, ListElements())), std::string("1 2"));
            assertEqual(integers(list.drop(1).reversed()), std::string("4 3 2"));
        });

        it("copies a tail once something else was consed onto it", [integers]() {
            // Built by conses, so its buffer has room for one more.
            const auto tail = ListElements().cons(Value::integer(4)).cons(Value::integer(3));
            const auto a = tail.cons(Value::integer(1));
            const auto b = tail.cons(Value::integer(2));
            assertTrue(a.sharesBufferWith(tail), "the first cons copied");
            assertFalse(b.sharesBufferWith(tail), "the second cons wrote into the shared buffer");
            assertEqual(integers(a), std::string("1 3 4"));
            assertEqual(integers(b), std::string("2 3 4"));
            assertEqual(integers(tail), std::string("3 4"));
        });

        it("keeps iterating while the list it walks grows", [integers]() {
            const ListElements list({Value::integer(1), Value::integer(2)});
            std::vector<ListElements> grown;
            std::string seen;
            for (const auto& element : list) {
                // Each cons pushes onto the buffer the loop reads, and may
                // reallocate it.
                for (int i = 0; i < 64; i++) {
                    grown.push_back((grown.empty() ? list : grown.back()).cons(element));
                }
                seen += (seen.empty() ? "" : " ") + element->toString();
            }
            assertEqual(seen, std::string("1 2"));
            assertEqual(integers(list), std::string("1 2"));
        });
    });

    return runAll();
}
