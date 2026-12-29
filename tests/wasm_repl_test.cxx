#include "test.hxx"
#include "../src/common/color.hxx"
#include <string>

struct KexReplSession;

extern "C" {
auto kex_repl_create() -> KexReplSession*;
auto kex_repl_destroy(KexReplSession* session) -> void;
auto kex_repl_set_inspect(KexReplSession* session, int inspect) -> void;
auto kex_repl_eval(KexReplSession* session, const char* source) -> const char*;
auto kex_repl_check(KexReplSession* session, const char* source) -> const char*;
auto kex_repl_complete(KexReplSession* session, const char* line, int start, const char* text)
    -> const char*;
}

using namespace test;

namespace {

auto eval(KexReplSession* session, const std::string& source) -> std::string {
    return kex_repl_eval(session, source.c_str());
}

auto importsUnitsSi(KexReplSession* session) -> void {
    auto imported = eval(session, "using Units.SI");
    assertTrue(imported.find("error:") == std::string::npos, imported);

    auto measured = eval(session, "3.meter");
    assertTrue(
        measured.find("symbol:") != std::string::npos &&
            measured.find("\"m\"") != std::string::npos,
        measured);
}

} // namespace

int main() {
    // kexhq/kex#89: the browser's `--no-inspect`.
    describe("Wasm REPL without the value echo", []() {
        it("prints what the program prints, and no value", []() {
            auto* session = kex_repl_create();
            kex_repl_set_inspect(session, 0);
            const auto value = eval(session, "1 + 1");
            const auto printed = eval(session, "IO.printLine(\"hi\")");
            kex_repl_destroy(session);
            assertEqual(value, std::string(""));
            assertTrue(printed.find("hi") != std::string::npos, printed);
            assertTrue(printed.find("=> ") == std::string::npos, printed);
        });
    });

    // kexhq/kex#1571: a playground sends a whole program as one chunk.
    describe("Wasm REPL with a whole program", []() {
        const auto run = [](const std::string& source) {
            auto* session = kex_repl_create();
            kex_repl_set_inspect(session, 0);
            auto printed = eval(session, source);
            kex_repl_destroy(session);
            return printed;
        };
        const std::string program = "let twice(n: Integer) -> Integer = n * 2\n"
                                    "\n"
                                    "main do\n"
                                    "  IO.printLine(twice(21))\n"
                                    "end\n";

        it("keeps its functions when a comment comes first", [run, program]() {
            const auto printed = run("# twice\n" + program);
            assertTrue(printed.find("42") != std::string::npos, printed);
        });

        it("keeps its functions after a blank line, a using or a constant", [run, program]() {
            for (const std::string& lead :
                 {std::string("\n"), std::string("using JSON\n"), std::string("let ONE = [1]\n")}) {
                const auto printed = run(lead + program);
                assertTrue(printed.find("42") != std::string::npos, lead + printed);
            }
        });

        it("reports an error on the line it was typed on", [run]() {
            const auto wrapped = run("main do\n  nope(1)\nend\n");
            assertTrue(wrapped.find(":2:3") != std::string::npos, wrapped);
            const auto bare = run("\nnope(1)");
            assertTrue(bare.find(":2:1") != std::string::npos, bare);
        });
    });

    // kexhq/kex#1683: what `kex -C --json` says, without running the program.
    describe("Wasm check", []() {
        const auto check = [](const std::string& source) {
            auto* session = kex_repl_create();
            std::string found = kex_repl_check(session, source.c_str());
            kex_repl_destroy(session);
            return found;
        };
        const auto has = [](const std::string& found, const std::string& part) {
            assertTrue(found.find(part) != std::string::npos, part + " in " + found);
        };

        it("answers an empty list for a program with nothing wrong", [check]() {
            for (const std::string& source :
                 {std::string(
                      "let twice(n: Integer) -> Integer = n * 2\n\n"
                      "main do\n  IO.printLine(twice(21))\nend\n"),
                  std::string("using JSON\n\nmain do\n  IO.printLine(stringify([1]))\nend\n"),
                  std::string(
                      "using Complex\n\nlet size(a: Complex) -> Float = a.abs\n\n"
                      "main do\n  IO.printLine(size(Complex.of(3.0, 4.0)))\nend\n"),
                  std::string("trait Shape do\n  area :> Float\nend\n"),
                  std::string("let x = 1\nx + 1\n")}) {
                assertEqual(check(source), std::string("[\n]\n"));
            }
        });

        it("refuses a side effect in a pure function", [check, has]() {
            const auto found = check("let hour -> Integer = DateTime.now.hour\n");
            has(found, "\"code\": \"KEXEF-0001\"");
            has(found, "\"line\": 1,\n    \"column\": 35");
        });

        it("reports every error, with the other places it is about", [check, has]() {
            const auto found = check(
                "type Shape = Circle(Integer) | Square(Integer)\n"
                "let area(s: Shape) -> Integer do\n"
                "  match s do\n    Circle(r) => r\n  end\nend\n"
                "let two = area(\"a\")\n");
            has(found, "\"code\": \"KEXET-0107\"");
            has(found, "`Shape` is declared here");
            has(found, "\"line\": 7");
        });

        it("places a syntax error", [check, has]() {
            const auto found = check("main do\n  IO.printLine(\"a\"\nend\n");
            has(found, "\"code\": \"KEXEP-0066\"");
            has(found, "\"line\": 3,\n    \"column\": 1");
        });

        it("does not run the program or see the session", []() {
            auto* session = kex_repl_create();
            kex_repl_set_inspect(session, 0);
            eval(session, "let one(n: Integer) -> Integer = n");
            const std::string unseen = kex_repl_check(session, "main do\n  one(1)\nend\n");
            assertTrue(unseen.find("KEXE") != std::string::npos, unseen);
            const std::string clean = kex_repl_check(
                session, "let one(n: Integer) -> Integer = n * 100\n\n"
                         "main do\n  IO.printLine(\"ran\")\nend\n");
            assertEqual(clean, std::string("[\n]\n"));
            const auto printed = eval(session, "IO.printLine(one(1))");
            kex_repl_destroy(session);
            assertEqual(printed, std::string("1\n"));
        });
    });

    describe("Wasm REPL session", []() {
        // A `using` stays with the session, so a later input is checked with
        // the operators it brings: `Integer * Complex` is one of Complex's.
        it("keeps a using for the inputs after it", []() {
            auto* session = kex_repl_create();
            eval(session, "using Complex");
            const auto bound = eval(session, "let z = 4 + 3 * Complex.I");
            const auto shown = eval(session, "z");
            const auto product = eval(session, "3 * Complex.I");
            const auto formatted = eval(session, "1234.5.to(String, Number.format`#.00`)");
            kex_repl_destroy(session);
            assertTrue(formatted.find("1234.50") != std::string::npos, formatted);
            assertTrue(bound.find("error") == std::string::npos, bound);
            assertTrue(shown.find("(4+3i)") != std::string::npos, shown);
            assertTrue(product.find("(0+3i)") != std::string::npos, product);
        });

        // The standard library as the native compiler describes it
        // (replInterfaces). Read from its source, `~Optional.wrap` stopped
        // with "resolved file does not define module Optional".
        it("checks against the standard library the native compiler describes", []() {
            auto* session = kex_repl_create();
            kex_repl_set_inspect(session, 0);
            const auto wrapped = eval(session, "IO.printLine([1, 2].map(~Optional.wrap))");
            kex_repl_destroy(session);
            assertTrue(wrapped.find("[Just(1), Just(2)]") != std::string::npos, wrapped);
        });

        it("resolves embedded standard-library modules", []() {
            auto* session = kex_repl_create();
            importsUnitsSi(session);
            kex_repl_destroy(session);
        });

        // An input runs on the checker's decisions, as in main.cxx's REPL: a
        // `Process.Shared` is an erased String at run time, and without them
        // `site.put` went to String ("Undefined function: put for String").
        it("runs an input on the checker's decisions", []() {
            auto* session = kex_repl_create();
            eval(
                session, "let site : Process.Shared<String> = "
                         "Process.Shared.named(\"wasm.site\")");
            const auto put = eval(session, "site.put(\"hi\")");
            const auto got = eval(session, "site.get");
            kex_repl_destroy(session);
            assertTrue(put.find("undefined function") == std::string::npos, put);
            assertTrue(
                got.find("\"hi\"") != std::string::npos &&
                    got.find("Optional<String>") != std::string::npos,
                got);
        });

        it("restores standard-library module roots after reset", []() {
            auto* session = kex_repl_create();
            eval(session, "/reset");
            importsUnitsSi(session);
            kex_repl_destroy(session);
        });

        // An input with a syntax error ran as whatever part of it parsed:
        // `let a =` answered `None : Optional`.
        // Refused as a syntax error: only some words were known to start a
        // definition, and the rest ran inside a `main` (kexhq/kex#1666).
        it("takes every kind of definition as an input of its own", []() {
            kex::color::enabled = false;
            auto* session = kex_repl_create();
            for (const auto* definition :
                 {"trait Sized do\n  area :> Integer\nend", "record Box do\n  side : Integer\nend",
                  "make Box, implement: Sized do\n  let area = @side * @side\nend",
                  "compiled do\n  let SEVEN = 7\nend",
                  "foul hi do\n  IO.printLine(\"hi there\")\nend", "distinct type Id = Integer",
                  "record Counter do\n  count : Integer = 0\nend",
                  "serving Counter do\n  slot count -> Integer = @count\nend"}) {
                const auto out = eval(session, definition);
                assertTrue(
                    out.find("rror") == std::string::npos, std::string(definition) + "\n" + out);
            }
            const auto area = eval(session, "Box { side: 3 }.area");
            const auto seven = eval(session, "SEVEN");
            const auto hi = eval(session, "hi()");
            kex_repl_destroy(session);
            kex::color::enabled = true;
            assertTrue(area.find("=> 9") != std::string::npos, area);
            assertTrue(seven.find("=> 7") != std::string::npos, seven);
            assertTrue(hi.find("hi there") != std::string::npos, hi);
        });

        it("names a syntax error instead of running the input", []() {
            kex::color::enabled = false;
            auto* session = kex_repl_create();
            const auto unfinished = eval(session, "let a =");
            const auto stray = eval(session, "1 + ,1");
            const auto after = eval(session, "let b = 2");
            kex_repl_destroy(session);
            kex::color::enabled = true;
            for (const auto& answer : {unfinished, stray}) {
                assertTrue(answer.find("KEXEP-0074") != std::string::npos, answer);
                assertTrue(answer.find("=> ") == std::string::npos, answer);
            }
            assertTrue(after.find("=> 2") != std::string::npos, after);
        });

        it("clears the screen with an ANSI escape sequence", []() {
            auto* session = kex_repl_create();
            auto cleared = eval(session, "/clear");
            // xterm.js renders the same escape as a real terminal; the bare
            // \x1b[2J (ED 2) is the part that actually wipes the screen.
            assertTrue(cleared.find("\x1b[2J") != std::string::npos, cleared);
            kex_repl_destroy(session);
        });

        // The same analysis as the native REPLs and the editor: a binding's
        // type comes from replaying it, not from reading its name as a type.
        it("completes a binding's members by its type", []() {
            auto* session = kex_repl_create();
            // A session record: the embedded prelude is absent natively.
            eval(session, "record Box do\n  size : Integer\nend");
            eval(session, "let b = Box { size: 1 }");
            const std::string completed = kex_repl_complete(session, "b.si", 0, "b.si");
            assertTrue(completed.find("b.size\n") != std::string::npos, completed);
            kex_repl_destroy(session);
        });

        // An opt-in module is checked from its source, as when a line runs.
        it("completes and types a value from an imported module", []() {
            kex::color::enabled = false;
            auto* session = kex_repl_create();
            eval(session, "using Complex");
            eval(session, "let z = Complex.I");
            const std::string completed = kex_repl_complete(session, "z.", 0, "z.");
            const auto type = eval(session, "/type z");
            kex_repl_destroy(session);
            kex::color::enabled = true;
            assertTrue(completed.find("z.conjugate\n") != std::string::npos, completed);
            assertTrue(type.find("z : Complex.Complex") != std::string::npos, type);
        });

        // kexhq/kex#728, #729: the browser answers as the native REPLs do.
        it("answers /type and /help from the checker", []() {
            kex::color::enabled = false;
            auto* session = kex_repl_create();
            eval(session, "let xs = [1, 2]");
            const auto first = eval(session, "/type List.first");
            const auto bound = eval(session, "/type xs");
            const auto help = eval(session, "/help List.first");
            kex_repl_destroy(session);
            assertTrue(first.find("List.first : [A] -> A?") != std::string::npos, first);
            assertTrue(bound.find("xs : [Integer]") != std::string::npos, bound);
            assertTrue(help.find("first :> X?") != std::string::npos, help);
            kex::color::enabled = true;
        });
    });

    return runAll();
}
