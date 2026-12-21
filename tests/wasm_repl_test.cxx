#include "test.hxx"
#include "../src/common/color.hxx"
#include <string>

struct KexReplSession;

extern "C" {
auto kex_repl_create() -> void;
auto kex_repl_created() -> KexReplSession*;
auto kex_repl_destroy(KexReplSession* session) -> void;
auto kex_repl_set_inspect(KexReplSession* session, int inspect) -> void;
auto kex_repl_eval(KexReplSession* session, const char* source) -> void;
auto kex_repl_last_result(KexReplSession* session) -> const char*;
auto kex_repl_complete(KexReplSession* session, const char* line, int start, const char* text)
    -> void;
auto kex_repl_last_completions(KexReplSession* session) -> const char*;
}

using namespace test;

namespace {

// As the npm package and web/index.html create one: built, then handed over.
auto createSession() -> KexReplSession* {
    kex_repl_create();
    return kex_repl_created();
}

auto eval(KexReplSession* session, const std::string& source) -> std::string {
    kex_repl_eval(session, source.c_str());
    return kex_repl_last_result(session);
}

auto importsUnitsSi(KexReplSession* session) -> void {
    auto imported = eval(session, "using Units.SI");
    assertTrue(imported.find("error:") == std::string::npos, imported);

    auto measured = eval(session, "3.meter");
    assertTrue(
        measured.find("notation:") != std::string::npos &&
            measured.find("\"m\"") != std::string::npos,
        measured);
}

} // namespace

int main() {
    // kexhq/kex#89: the browser's `--no-inspect`.
    describe("Wasm REPL without the value echo", []() {
        it("prints what the program prints, and no value", []() {
            auto* session = createSession();
            kex_repl_set_inspect(session, 0);
            const auto value = eval(session, "1 + 1");
            const auto printed = eval(session, "IO.printLine(\"hi\")");
            kex_repl_destroy(session);
            assertEqual(value, std::string(""));
            assertTrue(printed.find("hi") != std::string::npos, printed);
            assertTrue(printed.find("=> ") == std::string::npos, printed);
        });
    });

    describe("Wasm REPL session", []() {
        it("resolves embedded standard-library modules", []() {
            auto* session = createSession();
            importsUnitsSi(session);
            kex_repl_destroy(session);
        });

        // An input runs on the checker's decisions, as in main.cxx's REPL: a
        // `Process.Shared` is an erased String at run time, and without them
        // `site.put` went to String ("Undefined method: put for String").
        it("runs an input on the checker's decisions", []() {
            auto* session = createSession();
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
            auto* session = createSession();
            eval(session, "/reset");
            importsUnitsSi(session);
            kex_repl_destroy(session);
        });

        it("clears the screen with an ANSI escape sequence", []() {
            auto* session = createSession();
            auto cleared = eval(session, "/clear");
            // xterm.js renders the same escape as a real terminal; the bare
            // \x1b[2J (ED 2) is the part that actually wipes the screen.
            assertTrue(cleared.find("\x1b[2J") != std::string::npos, cleared);
            kex_repl_destroy(session);
        });

        // The same analysis as the native REPLs and the editor: a binding's
        // type comes from replaying it, not from reading its name as a type.
        it("completes a binding's members by its type", []() {
            auto* session = createSession();
            // A session record: the embedded prelude is absent natively.
            eval(session, "record Box do\n  size : Integer\nend");
            eval(session, "let b = Box { size: 1 }");
            kex_repl_complete(session, "b.si", 0, "b.si");
            const std::string completed = kex_repl_last_completions(session);
            assertTrue(completed.find("b.size\n") != std::string::npos, completed);
            kex_repl_destroy(session);
        });

        // kexhq/kex#728, #729: the browser answers as the native REPLs do.
        it("answers /type and /help from the checker", []() {
            kex::color::enabled = false;
            auto* session = createSession();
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
