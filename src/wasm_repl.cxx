// Minimal C API for embedding the interpreter's REPL semantics in a
// browser via a handful of extern "C" functions Emscripten can export
// directly — deliberately NOT reusing main.cxx's interactive REPL loop,
// which is built around a real blocking stdin (readline or a plain-stdin
// fallback), neither of which makes sense in a browser. One persistent
// Evaluator per session, one chunk of source evaluated per call, same
// cross-call state persistence already exercised by
// tests/interpreter_test.cxx's "a process spawned on one execute() call is
// reachable from a later call" test — a `let`/`spawn` on one call stays
// visible/alive on the next, matching what a real REPL user expects.
#include "common/color.hxx"
#include "common/diagnostics.hxx"
#include "semantic/analyzer.hxx"
#include "semantic/completion_at.hxx"
#include "common/prelude_interfaces.hxx"
#include "common/prelude_loader.hxx"
#include "hir/repl_input.hxx"
#include "common/repl_commands.hxx"
#include "common/version.hxx"
#include "help/api_help.hxx"
#include "help/describe.hxx"
#include "lexer/lexer.hxx"
#include "parser/parser.hxx"
#include "compiled/expand.hxx"
#include "interpreter/evaluator.hxx"
#include "semantic/analyzer.hxx"
#include "semantic/symbol_info.hxx"

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#else
#define EMSCRIPTEN_KEEPALIVE
#endif

#include <algorithm>
#include <memory>
#include <new> // IWYU pragma: keep (the standard declares placement new here)
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

// Every parsed Program must outlive anything that might still reference
// its AST — a `spawn`'d process captures raw pointers into the AST it was
// spawned from and
// can outlive the call that spawned it (e.g. a `loop { receive ... }`
// server, matching examples/proc_ping.kex). Kept alive for the whole
// session, same convention main.cxx's REPL uses (`replPrograms`, `new
// kex::ast::Program(...)`, never deleted).
std::vector<std::unique_ptr<kex::ast::Program>> g_programs;

} // namespace

struct KexReplSession {
    kex::interpreter::Evaluator evaluator{&kex::preludeSemanticInterfaces("")};
    std::string lastResult;
    // As main.cxx's REPL: the prelude's names, read once, and the session's
    // definitions, spliced into what completion checks, so tab completion in
    // the browser sees the names the native REPL's <TAB> does.
    std::vector<kex::semantic::SymbolInfo> preludeSymbols;
    std::string replAccumSource;
    // Local bindings entered so far, replayed ahead of the line being
    // completed so `x.` is typed by analysis (see kex_repl_complete).
    std::string replBindings;
    std::string lastCompletions;
    // Whether a value is echoed as `=> value : Type`; off is the browser's
    // `kex --no-inspect` (kex_repl_set_inspect).
    bool inspect = true;
};

extern "C" {

static std::string g_banner;

EMSCRIPTEN_KEEPALIVE
const char* kex_version() {
    return kex::versionString().c_str();
}

EMSCRIPTEN_KEEPALIVE
const char* kex_repl_banner() {
    std::ostringstream os;
    kex::printReplBanner(os, "wasm");
    g_banner = os.str();
    return g_banner.c_str();
}

// The session kex_repl_create built, until kex_repl_created hands it over.
static KexReplSession* g_created = nullptr;

// Builds a session, for kex_repl_created to hand over. Void, and called as
// kex_repl_eval is (ccall's {async: true}), for kex_repl_eval's reason:
// building a session runs Kex code on the interpreter's fibers. The first
// one reads the standard library's interfaces from its source
// (preludeSemanticInterfaces), which evaluates the `compiled do` blocks in
// it; under Asyncify every fiber switch unwinds the wasm stack back to JS. A
// value returned through that does not reach the caller: a synchronous ccall
// got 0 for the session from 0.4.0-rc.3 on, and every later call worked on a
// null session, corrupting memory (`error: __next_prime overflow` in Node, an
// uncaught exception from Kex.create() in a browser).
EMSCRIPTEN_KEEPALIVE
void kex_repl_create() {
    // web/index.html renders this through a real terminal emulator
    // (xterm.js), so leave ANSI colors on (the default) — output matches
    // the native REPL's coloring exactly, rendered by the terminal instead
    // of reimplemented in JS.
    auto* session = new KexReplSession();
    // Matches the real REPL's own mode — without it, each chunk's
    // top-level `main`-block wrapping pushes its own scope (see
    // execMainBlock's `!m_replMode && !block.synthetic` check), which
    // would make a `let` on one call invisible on the next.
    session->evaluator.setReplMode(true);
    // Same rule as the native REPL: a session may mock, because there is no
    // other code present for a mock to deceive (issue #144).
    session->evaluator.setMocksAllowed(true);
    // Opt-in stdlib modules are embedded at /stdlib. The native CLI adds its
    // discovered stdlib roots before evaluating REPL input; do the same here
    // so `using Units.SI` and other source-module imports resolve in wasm.
    session->evaluator.setModuleRoots(kex::standardLibraryModuleRoots());
    // The unified stdlib is embedded into MEMFS at /stdlib. Its prelude.kex
    // manifest selects the files indexed automatically.
    session->preludeSymbols = kex::semantic::symbolsOfFiles(
        kex::preludeFilesFromRoot("/stdlib"), kex::standardLibraryModuleRoots());
    g_created = session;
#ifdef __EMSCRIPTEN__
    // As at the end of kex_repl_eval (emscripten-core/emscripten#13302).
    emscripten_sleep(0);
#endif
}

// The session the last kex_repl_create built; a plain synchronous call, as
// kex_repl_last_result is. Each session is handed over once.
EMSCRIPTEN_KEEPALIVE
KexReplSession* kex_repl_created() {
    return std::exchange(g_created, nullptr);
}

EMSCRIPTEN_KEEPALIVE
void kex_repl_destroy(KexReplSession* session) {
    delete session;
}

// `--no-inspect` for the browser REPL: with 0, an input's value is not
// echoed, so only what the program prints itself is shown.
EMSCRIPTEN_KEEPALIVE
void kex_repl_set_inspect(KexReplSession* session, int inspect) {
    session->inspect = inspect != 0;
}

namespace {

// Same "is this a top-level definition, or a bare expression that needs
// wrapping in main do...end" heuristic main.cxx's real REPL uses —
// definitions (foul/type/record/module/make, or a `let`/`foul` that looks
// like a function def: name( before any =/do) parse as top-level items
// directly; everything else (a plain `let x = 5`, or any bare expression
// like `1 + 2`) gets wrapped so the grammar accepts it as a `main` body.
auto looksLikeTopLevelDef(const std::string& source) -> bool {
    auto startsWith = [&](const char* prefix) { return source.rfind(prefix, 0) == 0; };
    if (startsWith("module ") || startsWith("type ") || startsWith("record ") ||
        startsWith("make ") || startsWith("foul module ")) {
        return true;
    }
    size_t defOffset = std::string::npos;
    if (startsWith("let ")) {
        defOffset = 4;
    } else if (startsWith("foul ")) {
        defOffset = 5;
    }
    if (defOffset == std::string::npos) {
        return false;
    }

    auto parenPos = source.find('(', defOffset);
    auto eqPos = source.find('=', defOffset);
    auto doPos = source.find(" do", defOffset);
    return parenPos != std::string::npos && (eqPos == std::string::npos || parenPos < eqPos) &&
           (doPos == std::string::npos || parenPos < doPos);
}

} // namespace

// Evaluates one chunk of Kex source against this session's persistent
// Evaluator, storing the result in the session (see kex_repl_last_result)
// rather than returning it directly. Deliberately split this way: this
// function's call chain runs through execute()'s Asyncify-based fiber
// machinery, and a direct return value
// from an Asyncify-instrumented export was not reliably reaching the JS
// caller through ccall's async plumbing (confirmed with a hardcoded
// static-string return — still came back as a null pointer on the JS
// side, ruling out a memory-ownership bug specifically). Fetching the
// result via a separate, ordinary synchronous call sidesteps the issue
// entirely, since that call never touches Asyncify at all.
EMSCRIPTEN_KEEPALIVE
void kex_repl_eval(KexReplSession* session, const char* sourceIn) {
    using namespace kex;
    using namespace kex::interpreter;

    std::string source(sourceIn ? sourceIn : "");

    using Command = kex::ReplCommandKind;
    const auto command = kex::parseReplCommand(source);
    if (command.kind == Command::Exit) {
        session->lastResult = "";
        return;
    }
    // `/type <expr>` and `/help <name>`: the input checked in the session and
    // not run, answered as the native REPLs answer (help/describe.hxx).
    if (command.kind == Command::Type ||
        (command.kind == Command::Help && !command.argument.empty())) {
        std::ostringstream out;
        try {
            Lexer lexer(
                session->replAccumSource + "main do\n" + session->replBindings + command.argument +
                    "\nend\n",
                "<repl>");
            Parser parser(lexer.tokenizeAll(), "<repl>");
            auto program = std::make_unique<ast::Program>(parser.parseProgram());
            if (!parser.diagnostics().empty()) {
                throw std::runtime_error(parser.diagnostics().front().message);
            }
            semantic::Analyzer analyzer(&preludeSemanticInterfaces(""));
            analyzer.setIndexesNames(true);
            analyzer.analyze(*program);
            const ast::Expr* expr = nullptr;
            for (const auto& item : program->items) {
                if (const auto* main = std::get_if<std::unique_ptr<ast::MainBlock>>(&item);
                    main && *main && !(*main)->body.empty()) {
                    expr = (*main)->body.back().get();
                }
            }
            if (!expr) {
                session->lastResult = "  /type takes an expression: /type List.first\n";
                return;
            }
            if (command.kind == Command::Type) {
                help::printReplType(command.argument, analyzer, *expr, out, out);
            } else {
                help::ApiIndex own;
                try {
                    own.addSource("<repl>", session->replAccumSource, "");
                } catch (...) {}
                help::printReplNameHelp(
                    command.argument, analyzer, *expr, {&own, &help::standardLibraryIndex()}, out,
                    out);
            }
        } catch (const std::exception& e) {
            out << "  " << kex::diagnostics::formatBriefException(e, "  ") << "\n";
        }
        session->lastResult = out.str();
        return;
    }
    if (command.kind == Command::Help) {
        std::ostringstream os;
        kex::printReplHelp(os);
        session->lastResult = os.str();
        return;
    }
    if (command.kind == Command::Clear) {
        // xterm.js renders the same ANSI clear sequence as a real terminal.
        session->lastResult = kex::replClearScreenSequence();
        return;
    }
    if (command.kind == Command::Reset) {
        // Evaluator owns a Scheduler that keeps a reference back to its
        // Evaluator. Move-assignment from a temporary would leave that
        // reference pointing at the destroyed temporary, so rebuild the
        // evaluator in place instead.
        session->evaluator.~Evaluator();
        new (&session->evaluator) kex::interpreter::Evaluator();
        session->evaluator.setReplMode(true);
        session->evaluator.setMocksAllowed(true);
        session->evaluator.setModuleRoots(kex::standardLibraryModuleRoots());
        session->replAccumSource.clear();
        session->replBindings.clear();
        g_programs.clear();
        session->lastResult = "  (bindings cleared)\n";
        return;
    }
    if (command.kind == Command::Set || command.kind == Command::Unset ||
        command.kind == Command::With || command.kind == Command::Without) {
        session->lastResult = "  not yet implemented in the web REPL\n";
        return;
    }
    if (command.kind == Command::Load || command.kind == Command::Reload) {
        session->lastResult = "  not available in the web REPL (no filesystem)\n";
        return;
    }

    bool isDef = looksLikeTopLevelDef(source);
    std::string toParse = isDef ? source : ("main do\n" + source + "\nend\n");
    std::string result;

    try {
        Lexer lexer(toParse);
        auto tokens = lexer.tokenizeAll();
        Parser parser(std::move(tokens));
        g_programs.push_back(std::make_unique<ast::Program>(parser.parseProgram()));
        ast::Program* program = g_programs.back().get();

        // An expression is checked as the statements that run, against the
        // session's definitions and bindings (hir::checkReplInput), and runs
        // on the checker's decisions as main.cxx's REPL does. This REPL has
        // never refused an input the checker rejects, so one that fails the
        // check still runs, on the values alone.
        std::optional<hir::CheckedInput> checked;
        if (!isDef) {
            try {
                Lexer sessionLexer(
                    session->replAccumSource + "main do\n" + session->replBindings + "end\n",
                    "<repl>");
                Parser sessionParser(sessionLexer.tokenizeAll(), "<repl>");
                checked = hir::checkReplInput(
                    std::make_unique<ast::Program>(sessionParser.parseProgram()), *program, {},
                    nullptr, &preludeSemanticInterfaces(""));
            } catch (...) {
                checked.reset(); // a session history that does not re-parse
            }
        }
        session->evaluator.setProgram(
            checked && checked->program ? checked->program.get() : nullptr);
        struct Unset {
            interpreter::Evaluator& evaluator;
            ~Unset() {
                evaluator.setProgram(nullptr);
            }
        } unset{session->evaluator};

        size_t outputBefore = session->evaluator.output().size();
        auto value = session->evaluator.execute(*program);
        result = session->evaluator.output().substr(outputBefore);

        // As main.cxx's REPL: only definitions accumulate for completion,
        // since a bare expression like `1 + 2` isn't a name anything else
        // can reference.
        if (isDef) {
            session->replAccumSource += source + "\n";
        } else if (source.rfind("let ", 0) == 0 || source.rfind("var ", 0) == 0) {
            session->replBindings += source + "\n";
        }

        // Matches main.cxx's real REPL showResult lambda exactly (gray "=>"
        // and ":", plain value, cyan type — showTypes defaults to on there
        // too), so the two look identical once rendered through a real
        // terminal instead of a plain-text diff.
        if (session->inspect && !isDef && value &&
            !std::holds_alternative<UnitValue>(value->data)) {
            result += std::string(color::apply(color::gray)) + "=> " + color::apply(color::reset) +
                      value->inspect() + " " + color::apply(color::gray) + ":" +
                      color::apply(color::reset) + " " + color::apply(color::cyan) +
                      value->typeName() + color::apply(color::reset) + "\n";
        }
    } catch (const std::exception& e) {
        // Matches main.cxx's real REPL error formatting exactly (see its
        // `catch (const std::exception &e)` blocks) so the two look
        // identical once rendered through a real terminal.
        result = "  " + kex::diagnostics::formatBriefException(e, "  ") + "\n";
    } catch (...) {
        result = std::string("  ") + color::apply(color::red) +
                 "error:" + color::apply(color::reset) + " unknown failure\n";
    }

    session->lastResult = std::move(result);

#ifdef __EMSCRIPTEN__
    // Works around a real, documented Emscripten bug
    // (emscripten-core/emscripten#13302): a ccall(..., {async: true})'d
    // export that performs a Fiber-based context switch (fiber.cxx's
    // emscripten_fiber_swap — exactly what happens above whenever
    // `receive`/`receive timeout:`/`Task.await` actually blocks and the
    // scheduler switches processes) returns garbage to JS and can leave the
    // call replayed/duplicated, unless something Asyncify itself recognizes
    // (like emscripten_sleep) also runs before the function returns.
    // `emscripten_sleep(0)` is the issue's own documented workaround: it
    // still defers one tick to the browser event loop (imperceptible at
    // 0ms) but "kicks" Asyncify's return-value/rewind plumbing back onto
    // the right track. This resolves the yield-crossing Asyncify/JS-interop
    // bug that previously caused duplicated output and lost state.
    emscripten_sleep(0);
#endif
}

// Ordinary synchronous call, no Asyncify involvement — fetches whatever
// kex_repl_eval most recently produced. The returned pointer is owned by
// the session and only valid until the next kex_repl_eval call (or
// kex_repl_destroy); callers must copy it out immediately, matching the
// usual UTF8ToString(ptr)-right-after-the-call usage pattern.
EMSCRIPTEN_KEEPALIVE
const char* kex_repl_last_result(KexReplSession* session) {
    return session->lastResult.c_str();
}

// Tab completion through the same analysis main.cxx's REPLs and the LSP use
// (kex::semantic::completeAt): the line is spliced into the session's program
// — its definitions, then `main do` with its bindings replayed — so the
// receiver of `x.` is typed rather than guessed. `line` is the current input
// line, `start` where the word being completed begins (as GNU readline's own
// word-break scan would find it — web/index.html ports that scan to JS using
// the break-char set main.cxx configures), and `text` the word up to the
// cursor. Each result is a whole replacement for that word, one per line, for
// kex_repl_last_completions to hand over. Void and called async, as
// kex_repl_create and kex_repl_eval are: the check expands the session's
// `compiled do` blocks, which runs Kex code on the interpreter's fibers, and a
// value returned across a fiber switch does not reach a synchronous ccall.
EMSCRIPTEN_KEEPALIVE
void kex_repl_complete(KexReplSession* session, const char* lineIn, int start, const char* textIn) {
    using namespace kex;

    std::string line(lineIn ? lineIn : "");
    std::string text(textIn ? textIn : "");
    const auto wordStart = std::min(static_cast<size_t>(std::max(start, 0)), line.size());
    // Checked as the wasm REPL runs an input: parsed, expanded and analyzed,
    // against no prebuilt interfaces.
    const semantic::CompletionChecker check =
        [](const std::string& path,
           const std::string& source) -> std::optional<semantic::CheckedSource> {
        auto program = std::make_shared<ast::Program>();
        Lexer lexer(source, path);
        Parser parser(lexer.tokenizeAll(), path);
        *program = parser.parseProgram();
        std::vector<semantic::Diagnostic> diagnostics;
        compiled::ExpandOptions options;
        options.sourcePath = path;
        options.moduleRoots = standardLibraryModuleRoots();
        options.interfaces = &preludeSemanticInterfaces("");
        compiled::expand(*program, diagnostics, options);
        auto analyzer = std::make_shared<semantic::Analyzer>();
        analyzer->setEntryFiles({path});
        analyzer->setIndexesNames(true);
        analyzer->analyze(*program);
        return semantic::CheckedSource{program, analyzer, nullptr};
    };
    auto completion = semantic::completeReplInput(
        session->preludeSymbols, check, session->replAccumSource, session->replBindings, line, line,
        wordStart + text.size(), false, nullptr);
    const auto replaceFrom = std::max(completion.replaceFrom, wordStart);
    const auto lead = line.substr(wordStart, replaceFrom - wordStart);

    std::string joined;
    for (auto& m : completion.matches) {
        joined += lead + m;
        joined += '\n';
    }
    session->lastCompletions = std::move(joined);
#ifdef __EMSCRIPTEN__
    // As at the end of kex_repl_eval (emscripten-core/emscripten#13302).
    emscripten_sleep(0);
#endif
}

// What kex_repl_complete last found, fetched as kex_repl_last_result is: a
// plain synchronous call. The pointer is the session's, valid until the next
// kex_repl_complete.
EMSCRIPTEN_KEEPALIVE
const char* kex_repl_last_completions(KexReplSession* session) {
    return session->lastCompletions.c_str();
}

} // extern "C"
