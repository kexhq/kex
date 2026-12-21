#include "test.hxx"
#include "../src/lexer/lexer.hxx"
#include "../src/parser/parser.hxx"
#include "../src/interpreter/evaluator.hxx"
#include "../src/common/runtime_dir.hxx"
#include "../src/driver/dependencies.hxx"
#include <fstream>
#include <sstream>

using namespace kex;
using namespace kex::interpreter;
using namespace test;

auto readFile(const std::string& path) -> std::string {
    std::ifstream file(path);
    if (!file.is_open()) {
        return "";
    }
    std::stringstream buf;
    buf << file.rdbuf();
    return buf.str();
}

auto parseFile(const std::string& path) -> bool {
    auto source = readFile(path);
    if (source.empty()) {
        return false;
    }
    try {
        Lexer lexer(source, path);
        auto tokens = lexer.tokenizeAll();
        Parser parser(std::move(tokens), path);
        parser.parseProgram();
        return true;
    } catch (...) {
        return false;
    }
}

auto runFileWithRoots(const std::string& path, std::vector<std::string> roots) -> std::string {
    auto source = readFile(path);
    Lexer lexer(source, path);
    auto tokens = lexer.tokenizeAll();
    Parser parser(std::move(tokens), path);
    auto program = parser.parseProgram();
    // As the walker runs a program: its modules merged in, expanded and
    // checked first.
    const auto checked =
        driver::prepareForWalker(program, roots, &defaultPreludeInterfaces(), path);
    Evaluator evaluator;
    evaluator.setModuleRoots(std::move(roots));
    evaluator.setProgram(&*checked->program);
    evaluator.execute(program);
    return evaluator.output();
}

auto runFile(const std::string& path) -> std::string {
    return runFileWithRoots(path, {"src/stdlib"});
}

// Like runFile, but reports success/failure instead of throwing — used to
// catch examples that parse fine but blow up at runtime (e.g. calling a
// stdlib function that was never registered).
auto runFileOk(const std::string& path) -> bool {
    try {
        runFile(path);
        return true;
    } catch (...) {
        return false;
    }
}

int main() {
    describe("Examples — All Parse", []() {
        it("basics.kex", []() { assertTrue(parseFile("examples/basics.kex")); });
        it("backticks.kex", []() { assertTrue(parseFile("examples/backticks.kex")); });
        it("closures.kex", []() { assertTrue(parseFile("examples/closures.kex")); });
        it("error_handling.kex", []() { assertTrue(parseFile("examples/error_handling.kex")); });
        it("generics.kex", []() { assertTrue(parseFile("examples/generics.kex")); });
        it("regexes.kex", []() { assertTrue(parseFile("examples/regexes.kex")); });
        it("json_parser.kex", []() { assertTrue(parseFile("examples/json_parser.kex")); });
        it("json_stdlib.kex", []() { assertTrue(parseFile("examples/json_stdlib.kex")); });
        it("template_stdlib.kex", []() { assertTrue(parseFile("examples/template_stdlib.kex")); });
        it("loop_counter.kex", []() { assertTrue(parseFile("examples/loop_counter.kex")); });
        it("maps.kex", []() { assertTrue(parseFile("examples/maps.kex")); });
        it("modules.kex", []() { assertTrue(parseFile("examples/modules.kex")); });
        it("mutating.kex", []() { assertTrue(parseFile("examples/mutating.kex")); });
        it("pattern_matching.kex",
           []() { assertTrue(parseFile("examples/pattern_matching.kex")); });
        it("real_world.kex", []() { assertTrue(parseFile("examples/real_world.kex")); });
        it("serving_shared_document.kex",
           []() { assertTrue(parseFile("examples/serving_shared_document.kex")); });
        it("serving_rate_limiter.kex",
           []() { assertTrue(parseFile("examples/serving_rate_limiter.kex")); });
        it("net_values.kex", []() { assertTrue(parseFile("examples/net_values.kex")); });
        // BEAM-only (Net.HTTP.Server/WebSocket are unavailable on the
        // tree-walking interpreter), so parse-checked here rather than run
        // below — see spec/net_websocket_server_beam.kex for the executed
        // coverage of this same shape.
        it("websocket_chat.kex", []() { assertTrue(parseFile("examples/websocket_chat.kex")); });
        it("records.kex", []() { assertTrue(parseFile("examples/records.kex")); });
        it("streams.kex", []() { assertTrue(parseFile("examples/streams.kex")); });
        it("testing.kex", []() { assertTrue(parseFile("examples/testing.kex")); });
        it("types.kex", []() { assertTrue(parseFile("examples/types.kex")); });
        it("units_data.kex", []() { assertTrue(parseFile("examples/units_data.kex")); });
        it("units_si.kex", []() { assertTrue(parseFile("examples/units_si.kex")); });
        it("city_distance.kex", []() { assertTrue(parseFile("examples/city_distance.kex")); });
        it("dimensions.kex", []() { assertTrue(parseFile("examples/dimensions.kex")); });
        it("vectors.kex", []() { assertTrue(parseFile("examples/vectors.kex")); });
        it("vectors_advanced.kex",
           []() { assertTrue(parseFile("examples/vectors_advanced.kex")); });
        it("env.kex", []() { assertTrue(parseFile("examples/env.kex")); });
        it("capabilities.kex", []() { assertTrue(parseFile("examples/capabilities.kex")); });
        it("fizzbuzz.kex", []() { assertTrue(parseFile("examples/fizzbuzz.kex")); });
        it("cluster/store_node.kex",
           []() { assertTrue(parseFile("examples/cluster/store_node.kex")); });
        it("cluster/client_node.kex",
           []() { assertTrue(parseFile("examples/cluster/client_node.kex")); });
        it("cluster/lib/store.kex",
           []() { assertTrue(parseFile("examples/cluster/lib/store.kex")); });
        it("fizzbuzz_abstraction.kex",
           []() { assertTrue(parseFile("examples/fizzbuzz_abstraction.kex")); });
        it("fizzbuzz_functional.kex",
           []() { assertTrue(parseFile("examples/fizzbuzz_functional.kex")); });
        it("fizzbuzz_pattern_matching.kex",
           []() { assertTrue(parseFile("examples/fizzbuzz_pattern_matching.kex")); });
        it("fizzbuzz_recursive.kex",
           []() { assertTrue(parseFile("examples/fizzbuzz_recursive.kex")); });
        it("fizzbuzz_simple.kex", []() { assertTrue(parseFile("examples/fizzbuzz_simple.kex")); });
        it("hello.kex", []() { assertTrue(parseFile("examples/hello.kex")); });
        it("stdlib_demo.kex", []() { assertTrue(parseFile("examples/stdlib_demo.kex")); });
        it("test_union.kex", []() { assertTrue(parseFile("examples/test_union.kex")); });
        it("compiled_sql.kex", []() { assertTrue(parseFile("examples/compiled_sql.kex")); });
        it("compiled_css.kex", []() { assertTrue(parseFile("examples/compiled_css.kex")); });
        // Process examples — parse (and, below, run) on both the
        // tree-walking interpreter and the BEAM backend (`kex --run`).
        it("proc_ping.kex", []() { assertTrue(parseFile("examples/proc_ping.kex")); });
        it("proc_link.kex", []() { assertTrue(parseFile("examples/proc_link.kex")); });
        it("proc_supervisor.kex", []() { assertTrue(parseFile("examples/proc_supervisor.kex")); });
        it("proc_task.kex", []() { assertTrue(parseFile("examples/proc_task.kex")); });
        it("processes.kex", []() { assertTrue(parseFile("examples/processes.kex")); });
        it("parser_combinators/main.kex",
           []() { assertTrue(parseFile("examples/parser_combinators/main.kex")); });
        it("parser_combinators/lib/combinators.kex",
           []() { assertTrue(parseFile("examples/parser_combinators/lib/combinators.kex")); });
        it("parsing_stdlib.kex", []() { assertTrue(parseFile("examples/parsing_stdlib.kex")); });
        it("brew.kex", []() { assertTrue(parseFile("examples/brew.kex")); });
        it("christmas.kex", []() { assertTrue(parseFile("examples/christmas.kex")); });
        it("functor.kex", []() { assertTrue(parseFile("examples/functor.kex")); });
        it("kettle.kex", []() { assertTrue(parseFile("examples/kettle.kex")); });
        it("monad.kex", []() { assertTrue(parseFile("examples/monad.kex")); });
        it("orders.kex", []() { assertTrue(parseFile("examples/orders.kex")); });
        it("shopping_list.kex", []() { assertTrue(parseFile("examples/shopping_list.kex")); });
        it("tab.kex", []() { assertTrue(parseFile("examples/tab.kex")); });
    });

    // Parsing is not enough to catch regressions like a stdlib function
    // that's referenced but never registered — only running the example
    // surfaces that. Every example is expected to run without throwing.
    describe("Examples — All Run", []() {
        it("basics.kex", []() { assertTrue(runFileOk("examples/basics.kex")); });
        it("backticks.kex", []() { assertTrue(runFileOk("examples/backticks.kex")); });
        it("closures.kex", []() { assertTrue(runFileOk("examples/closures.kex")); });
        it("compiled_sql.kex", []() { assertTrue(runFileOk("examples/compiled_sql.kex")); });
        it("compiled_css.kex", []() { assertTrue(runFileOk("examples/compiled_css.kex")); });
        it("env.kex", []() { assertTrue(runFileOk("examples/env.kex")); });
        it("capabilities.kex", []() { assertTrue(runFileOk("examples/capabilities.kex")); });
        it("error_handling.kex", []() { assertTrue(runFileOk("examples/error_handling.kex")); });
        it("fizzbuzz.kex", []() { assertTrue(runFileOk("examples/fizzbuzz.kex")); });
        it("fizzbuzz_functional.kex",
           []() { assertTrue(runFileOk("examples/fizzbuzz_functional.kex")); });
        it("fizzbuzz_pattern_matching.kex",
           []() { assertTrue(runFileOk("examples/fizzbuzz_pattern_matching.kex")); });
        it("fizzbuzz_recursive.kex",
           []() { assertTrue(runFileOk("examples/fizzbuzz_recursive.kex")); });
        it("fizzbuzz_simple.kex", []() { assertTrue(runFileOk("examples/fizzbuzz_simple.kex")); });
        it("generics.kex", []() { assertTrue(runFileOk("examples/generics.kex")); });
        it("hello.kex", []() { assertTrue(runFileOk("examples/hello.kex")); });
        it("loop_counter.kex", []() { assertTrue(runFileOk("examples/loop_counter.kex")); });
        it("maps.kex", []() { assertTrue(runFileOk("examples/maps.kex")); });
        it("modules.kex", []() { assertTrue(runFileOk("examples/modules.kex")); });
        it("mutating.kex", []() { assertTrue(runFileOk("examples/mutating.kex")); });
        it("net_values.kex", []() { assertTrue(runFileOk("examples/net_values.kex")); });
        it("pattern_matching.kex",
           []() { assertTrue(runFileOk("examples/pattern_matching.kex")); });
        it("proc_ping.kex", []() { assertTrue(runFileOk("examples/proc_ping.kex")); });
        it("proc_link.kex", []() { assertTrue(runFileOk("examples/proc_link.kex")); });
        it("proc_supervisor.kex", []() { assertTrue(runFileOk("examples/proc_supervisor.kex")); });
        it("proc_task.kex", []() { assertTrue(runFileOk("examples/proc_task.kex")); });
        it("processes.kex", []() { assertTrue(runFileOk("examples/processes.kex")); });
        it("real_world.kex", []() { assertTrue(runFileOk("examples/real_world.kex")); });
        it("records.kex", []() { assertTrue(runFileOk("examples/records.kex")); });
        it("regexes.kex", []() { assertTrue(runFileOk("examples/regexes.kex")); });
        it("stdlib_demo.kex", []() { assertTrue(runFileOk("examples/stdlib_demo.kex")); });
        it("test_union.kex", []() { assertTrue(runFileOk("examples/test_union.kex")); });
        it("types.kex", []() { assertTrue(runFileOk("examples/types.kex")); });
        it("units_data.kex", []() { assertTrue(runFileOk("examples/units_data.kex")); });
        it("units_si.kex", []() { assertTrue(runFileOk("examples/units_si.kex")); });
        it("city_distance.kex", []() { assertTrue(runFileOk("examples/city_distance.kex")); });
        it("dimensions.kex",
           []() { assertEqual(runFile("examples/dimensions.kex"), "true\n-1\ntrue\n"); });
        it("vectors.kex", []() { assertTrue(runFileOk("examples/vectors.kex")); });
        it("vectors_advanced.kex",
           []() { assertTrue(runFileOk("examples/vectors_advanced.kex")); });

        it("json_parser.kex", []() {
            // Used to fail with "Undefined function: parse" — Float had no
            // static `parse` (see registerIntegerBuiltins's Float::parse).
            auto output = runFile("examples/json_parser.kex");
            assertTrue(output.find("Parsed: JsonObject(") != std::string::npos, output);
        });
        it("json_stdlib.kex", []() {
            auto output = runFile("examples/json_stdlib.kex");
            assertEqual(output, std::string("{\"active\":true,\"name\":\"Kex\"}\n"));
        });
        it("parsing_stdlib.kex", []() {
            auto output = runFile("examples/parsing_stdlib.kex");
            assertEqual(output, std::string("123|abc\n"));
        });
        it("template_stdlib.kex", []() {
            auto output = runFile("examples/template_stdlib.kex");
            assertTrue(
                output.find(R"("tags": Tags(["changelog", "public"]))") != std::string::npos,
                output);
            assertTrue(
                output.find(R"("title": Scalar("Release notes"))") != std::string::npos, output);
            assertTrue(
                output.find(R"(TemplateParam { name: "title", type: "String" })") !=
                    std::string::npos,
                output);
            assertTrue(
                output.find(R"(TemplateParam { name: "draft", type: "Bool" })") !=
                    std::string::npos,
                output);
            assertTrue(
                output.find(R"(TemplateParam { name: "tags", type: "[String]" })") !=
                    std::string::npos,
                output);
            assertTrue(output.find(R"(Interpolate("title"))") != std::string::npos, output);
            assertTrue(output.find(R"(Control("if draft"))") != std::string::npos, output);
            assertTrue(
                output.find(R"(Comment("internal note, never rendered"))") != std::string::npos,
                output);
            assertTrue(
                output.find(R"x(InterpolateRaw("tags.join(\", \")"))x") != std::string::npos,
                output);
        });
        it("testing.kex", []() {
            // Rewritten to use real, parenthesized describe/it/assert
            // calls (see registerTestBuiltins) against a User record and
            // Integer.even?/odd? defined right in the example — the
            // original relied on bare no-parens calls (unsupported) and on
            // Mock/before/MyServer/Config/dividesBy?, none of which exist.
            auto output = runFile("examples/testing.kex");
            assertTrue(output.find("5 passed, 0 failed") != std::string::npos, output);
        });
    });

    // These are shown on kex.run with their output, so the output is part of
    // the example. IO.inspect writes to stderr, which runFile leaves out.
    describe("Examples — Shown on kex.run", []() {
        it("christmas.kex", []() {
            assertEqual(
                runFile("examples/christmas.kex"), std::string(
                                                       "Friday\n2027-01-01\nSaturday\n"
                                                       "2026. december 26., szombat\n01:00:00\n"));
        });
        it("orders.kex", []() {
            assertEqual(
                runFile("examples/orders.kex"),
                std::string(
                    "shipped: Shipped(\"1Z999\")\nrefused: not paid yet\n"
                    "refused: cancelled: no stock\n"));
        });
        it("kettle.kex", []() {
            assertEqual(
                runFile("examples/kettle.kex"),
                std::string("480000.0 J\n48.67 kWh\n€14.60 a year\n"));
        });
        it("tab.kex", []() {
            assertEqual(
                runFile("examples/tab.kex"),
                std::string("table 4: 3 items, 1050 cents\ntable 4: 0 items, 0 cents\n"));
        });
        it("functor.kex", []() {
            assertEqual(runFile("examples/functor.kex"), std::string("[360, 280]\n[800, 200]\n"));
        });
        it("monad.kex", []() { assertTrue(runFileOk("examples/monad.kex")); });
        it("brew.kex", []() {
            // The last line has the time it took.
            auto output = runFile("examples/brew.kex");
            assertTrue(
                output.starts_with(
                    "latte after 300 ms\ntea after 100 ms\n"
                    "mocha after 200 ms\nall three in "),
                output);
        });
        it("shopping_list.kex", []() {
            assertEqual(
                runFile("examples/shopping_list.kex"),
                std::string("1\n2\n[\"milk\", \"coffee\"]\n"));
        });
    });

    describe("Examples — Run (vectors.kex)", []() {
        it("computes vector operations correctly", []() {
            auto output = runFile("examples/vectors.kex");
            assertTrue(output.find("a + b = (4.0, 6.0)") != std::string::npos);
            assertTrue(output.find("a * 2 = (6.0, 8.0)") != std::string::npos);
            assertTrue(output.find("a . b = 11.0") != std::string::npos);
            assertTrue(output.find("|a|^2 = 25.0") != std::string::npos);
            assertTrue(output.find("v1 x v2 = (0.0, 0.0, 1.0)") != std::string::npos);
            assertTrue(output.find("v3 + v4 = (5.0, 7.0, 9.0)") != std::string::npos);
            assertTrue(output.find("v3 . v4 = 32.0") != std::string::npos);
        });
    });

    describe("Examples — Run (vectors_advanced.kex)", []() {
        it("runs and produces output", []() {
            auto output = runFile("examples/vectors_advanced.kex");
            assertTrue(output.find("Static Constructors") != std::string::npos);
            assertTrue(output.find("Receiver Functions") != std::string::npos);
            assertTrue(output.find("Interpolation") != std::string::npos);
        });
    });

    describe("Examples — Run (stdlib_demo.kex)", []() {
        it("list operations work", []() {
            auto output = runFile("examples/stdlib_demo.kex");
            assertTrue(output.find("sorted: [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]") != std::string::npos);
            assertTrue(output.find("sum: 55") != std::string::npos);
            // Optional implements Showable: an interpolated Just shows the
            // value alone, None shows nothing.
            assertTrue(output.find("min: 1") != std::string::npos);
            assertTrue(output.find("max: 10") != std::string::npos);
        });

        it("higher-order functions work", []() {
            auto output = runFile("examples/stdlib_demo.kex");
            assertTrue(
                output.find("doubled: [20, 6, 14, 2, 18, 8, 12, 4, 16, 10]") != std::string::npos);
            assertTrue(output.find("evens: [10, 4, 6, 2, 8]") != std::string::npos);
            assertTrue(output.find("reduce product: 120") != std::string::npos);
        });

        it("string operations work", []() {
            auto output = runFile("examples/stdlib_demo.kex");
            assertTrue(output.find("trimmed: 'Hello, Kex!'") != std::string::npos);
            assertTrue(output.find("upperCase: 'HELLO, KEX!'") != std::string::npos);
            assertTrue(output.find("reversed: 'olleh'") != std::string::npos);
            assertTrue(output.find("joined: one | two | three | four") != std::string::npos);
        });

        it("recursion works", []() {
            auto output = runFile("examples/stdlib_demo.kex");
            assertTrue(output.find("factorial(10) = 3628800") != std::string::npos);
            assertTrue(
                output.find("fibonacci: [0, 1, 1, 2, 3, 5, 8, 13, 21, 34, 55]") !=
                std::string::npos);
        });

        it("records and pattern matching work", []() {
            auto output = runFile("examples/stdlib_demo.kex");
            assertTrue(output.find("grade for 87: B") != std::string::npos);
            assertTrue(output.find("user: Sam, age 32") != std::string::npos);
            assertTrue(output.find("adults: 2") != std::string::npos);
            assertTrue(output.find(R"(names: ["Alice", "Bob", "Charlie"])") != std::string::npos);
        });

        it("shorthand lambdas work", []() {
            auto output = runFile("examples/stdlib_demo.kex");
            assertTrue(output.find("count evens: 5") != std::string::npos);
            assertTrue(output.find("count odds: 5") != std::string::npos);
        });
    });

    describe("Examples — Run (parser_combinators)", []() {
        // A multi-file module: main.kex imports the `Parsing` combinator
        // library from lib/parsing.kex, resolved the same way the CLI does
        // (a `lib` root beside the entry file).
        auto runMain = []() {
            return runFileWithRoots(
                "examples/parser_combinators/main.kex",
                {"examples/parser_combinators/lib", "src/stdlib"});
        };
        it("parses and evaluates arithmetic expressions", [runMain]() {
            auto output = runMain();
            assertTrue(output.find("42 => 42 = 42") != std::string::npos, output);
            assertTrue(output.find("3 + 5 => (3 + 5) = 8") != std::string::npos, output);
            assertTrue(output.find("1 + 2 * 3 => (1 + (2 * 3)) = 7") != std::string::npos, output);
            assertTrue(
                output.find("10 - 7 + 2 => (10 - (7 + 2)) = 1") != std::string::npos, output);
        });
    });

    return runAll();
}
