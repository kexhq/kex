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
#include "driver/dependencies.hxx"
#include "interpreter/evaluator.hxx"
#include "module/resolver.hxx"
#include "validation/tag_validator.hxx"
#include "semantic/analyzer.hxx"
#include "semantic/symbol_info.hxx"

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#else
#define EMSCRIPTEN_KEEPALIVE
#endif

#include <algorithm>
#include <iterator>
#include <memory>
#include <new> // IWYU pragma: keep (the standard declares placement new here)
#include <sstream>
#include <stdexcept>
#include <string>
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

// What an export that may run Kex code returns: `value`, after a zero-length
// sleep. JS calls these exports with ccall(..., {async: true}), whose promise
// takes the export's return value from the rewind that ends an Asyncify sleep.
// The interpreter runs Kex code on fibers (fiber.cxx), and a fiber switch
// unwinds the export too, but its rewind goes through Emscripten's fiber
// trampoline, which settles no promise. ccall then answered with whatever value
// the unwind left behind: a session pointer of 0 from 0.4.0-rc.3 on, and
// output repeated or lost from an eval whose process blocked. One sleep as the
// last step leaves the promise to Asyncify's own path, which resolves it with
// this value (emscripten-core/emscripten#13302). It costs one turn of the
// event loop. Every call goes through here, whether or not it switched
// fibers, because whether one does depends on the Kex code that runs.
// Where the snapshot `--build-stdlib` wrote is: in the browser, where
// CMakeLists.txt mounts it from the native build the wasm one was configured
// with (KEX_PREBUILT_RUNTIME_DIR); compiled natively, as wasm_repl_test does,
// the build's own runtime directory.
auto replRuntimeDir() -> std::string {
#ifdef __EMSCRIPTEN__
    return "/runtime";
#else
    return kex::prebuiltRuntimeBeamDir();
#endif
}

// The standard library as the native compiler describes it: the snapshot
// beside its compiled prelude, which the native and wasm CLIs check against.
// Read from the stdlib's source instead, signatures lost what only checking
// gives them (a trait-tied result, a variant written as a type, an inferred
// type), and the browser refused or accepted what no other front end did
// (kexhq/kex#1586). A wasm build configured without a native one still reads
// the source.
auto replInterfaces() -> const kex::semantic::ImportedInterfaces& {
    static const auto shipped = kex::beam::readShippedInterfaces(replRuntimeDir());

    return shipped ? *shipped : kex::preludeSemanticInterfaces("");
}

// Adds the source of every module `program` names (`using Complex`,
// `Complex.I`), as the native REPL's prepareSession does. Without it the
// checker knew no `Complex.I`: a line using one ran without the checker's
// decisions ("cannot multiply Integer and Complex.Complex"), and `z.` had no
// type to complete.
auto mergeNamedModules(kex::ast::Program& program) -> void {
    const auto roots = kex::standardLibraryModuleRoots();
    const auto* interfaces = &replInterfaces();
    auto dependencies = kex::driver::loadDependencies(
        program, roots, interfaces, kex::driver::sourceModulesNamedBy(program));
    kex::driver::mergeDependencies(program, dependencies, roots, interfaces);
}

template <typename T>
auto settled(T value) -> T {
#ifdef __EMSCRIPTEN__
    emscripten_sleep(0);
#endif
    return value;
}

} // namespace

struct KexReplSession {
    kex::interpreter::Evaluator evaluator{&replInterfaces()};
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
    std::string lastCheck;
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

// A new session. Building one may run Kex code: without the native build's
// snapshot, the first reads the standard library's interfaces from its source
// (replInterfaces), which evaluates the `compiled do` blocks in it on the
// interpreter's fibers. Hence settled, as every export that runs Kex code
// (see there).
EMSCRIPTEN_KEEPALIVE
KexReplSession* kex_repl_create() {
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
    return settled(session);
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
// Whether the statement at `first` declares something at the top level, as
// Parser::parseTopLevelItem tells it: by its first word, and for a `let`, by a
// parameter list, since one without is a binding of the session.
auto looksLikeTopLevelDef(
    std::vector<kex::Token>::const_iterator first,
    std::vector<kex::Token>::const_iterator last,
    const std::string& source) -> bool {
    using kex::TokenType;
    switch (first->type) {
        case TokenType::Module:
        case TokenType::Capability:
        case TokenType::Type:
        case TokenType::Record:
        case TokenType::Trait:
        case TokenType::Make:
        case TokenType::Serving:
        case TokenType::Compiled:
        case TokenType::Foul: return true;
        case TokenType::LowerIdent: {
            const auto next = std::next(first);
            return first->value == "distinct" && next != last && next->type == TokenType::Type;
        }
        case TokenType::Let: break;
        default: return false;
    }

    const auto start = static_cast<std::size_t>(first->location.startOffset);
    const auto parenPos = source.find('(', start);
    const auto eqPos = source.find('=', start);
    const auto doPos = source.find(" do", start);
    return parenPos != std::string::npos && (eqPos == std::string::npos || parenPos < eqPos) &&
           (doPos == std::string::npos || parenPos < doPos);
}

// C++ helpers inside this file's `extern "C"` block.
extern "C++" {

// Whether a chunk is a whole program, to parse as it stands, rather than an
// input to run as the body of a `main`. A playground sends a program as one
// chunk, and what comes first need not be a definition: a comment, a blank
// line, a `using` or a constant (kexhq/kex#1571). So a `main` at the start of
// a line makes it a program, and otherwise the first word decides, after the
// comments and blank lines the lexer has already dropped.
auto isWholeProgram(const std::vector<kex::Token>& tokens, const std::string& source) -> bool {
    using kex::TokenType;
    const bool topLevelMain = std::ranges::any_of(tokens, [](const kex::Token& token) {
        return token.type == TokenType::Main && token.location.column == 1;
    });
    if (topLevelMain) {
        return true;
    }
    const auto first = std::ranges::find_if(
        tokens, [](const kex::Token& token) { return token.type != TokenType::Newline; });
    if (first == tokens.end() || first->type == TokenType::Eof || first->startOffset < 0) {
        return false;
    }
    // A `using` is kept with the session's definitions, as the native REPL
    // keeps it: run inside a `main`, it never reached a later input's check.
    if (first->type == TokenType::Using) {
        return true;
    }

    return looksLikeTopLevelDef(first, tokens.end(), source);
}

// `tokens` as the body of a `main do ... end`. The wrapper is added as
// tokens, not as text in front of the input, so every token keeps the line
// and column it has in what was typed: a text wrapper put each error one
// line too low.
auto wrappedInMain(std::vector<kex::Token> tokens) -> std::vector<kex::Token> {
    using kex::TokenType;
    const auto at = [](TokenType type, const char* text, const kex::SourceLocation& location) {
        kex::Token token{type, text, location};
        return token;
    };
    const kex::SourceLocation start =
        tokens.empty() ? kex::SourceLocation{} : tokens.front().location;
    const kex::Token eof = tokens.empty() ? at(TokenType::Eof, "", start) : tokens.back();
    if (!tokens.empty() && tokens.back().type == TokenType::Eof) {
        tokens.pop_back();
    }
    std::vector<kex::Token> wrapped;
    wrapped.reserve(tokens.size() + 6);
    wrapped.push_back(at(TokenType::Main, "main", start));
    wrapped.push_back(at(TokenType::Do, "do", start));
    wrapped.push_back(at(TokenType::Newline, "\n", start));
    std::ranges::move(tokens, std::back_inserter(wrapped));
    wrapped.push_back(at(TokenType::Newline, "\n", eof.location));
    wrapped.push_back(at(TokenType::End, "end", eof.location));
    wrapped.push_back(eof);

    return wrapped;
}

} // extern "C++"

} // namespace

// Evaluates one chunk of Kex source against this session's persistent
// Evaluator, leaving what it printed and its value in session->lastResult.
static void evaluate(KexReplSession* session, const char* sourceIn) {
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
            mergeNamedModules(*program);
            semantic::Analyzer analyzer(&replInterfaces());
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

    std::string result;

    try {
        Lexer lexer(source);
        auto tokens = lexer.tokenizeAll();
        const bool isDef = isWholeProgram(tokens, source);
        Parser parser(isDef ? std::move(tokens) : wrappedInMain(std::move(tokens)));
        auto parsed = std::make_unique<ast::Program>(parser.parseProgram());
        kex::diagnostics::throwOnParseErrors(parser);
        g_programs.push_back(std::move(parsed));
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
                    mergeNamedModules, &replInterfaces());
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
}

// What one chunk of Kex source printed and its value, as main.cxx's REPL
// shows them. The pointer is the session's, valid until its next eval.
EMSCRIPTEN_KEEPALIVE
const char* kex_repl_eval(KexReplSession* session, const char* source) {
    evaluate(session, source);
    return settled(session->lastResult.c_str());
}

// Checks a whole program as `kex -C` does, without running it, and answers its
// diagnostics as `kex -C --json` prints them (kexhq/kex#1683). The program is
// checked on its own: what the session has evaluated is not seen, and the
// session is left as it was. The walker is the backend, since it is what
// kex_repl_eval runs. Expanding `compiled do` blocks runs Kex code: hence
// settled. The pointer is the session's, valid until its next check.
EMSCRIPTEN_KEEPALIVE
const char* kex_repl_check(KexReplSession* session, const char* sourceIn) {
    using namespace kex;

    const std::string source(sourceIn ? sourceIn : "");
    const std::string path = "<stdin>";
    std::vector<semantic::Diagnostic> found;
    try {
        const auto tokens = Lexer(source, path).tokenizeAll();
        Parser parser(tokens, path);
        ast::Program program = parser.parseProgram();
        auto parseDiagnostics = parser.diagnostics();
        // Statements with no `main` around them, which kex_repl_eval runs too.
        if (!parseDiagnostics.empty()) {
            Parser bodyParser(wrappedInMain(tokens), path);
            ast::Program body = bodyParser.parseProgram();
            if (bodyParser.diagnostics().empty()) {
                program = std::move(body);
                parseDiagnostics.clear();
            }
        }
        for (const auto& parsed : parseDiagnostics) {
            found.push_back(diagnostics::fromParseDiagnostic(parsed));
        }

        compiled::ExpandOptions options;
        options.sourcePath = path;
        options.moduleRoots = standardLibraryModuleRoots();
        options.interfaces = &replInterfaces();
        if (compiled::expand(program, found, options)) {
            semantic::Analyzer analyzer(&replInterfaces());
            analyzer.setModuleLocator([resolver = module::Resolver(options.moduleRoots)](
                                          const std::string& name, const std::string& current) {
                return resolver.resolve(name, current).has_value();
            });
            analyzer.setEntryFiles({path});
            analyzer.setTargetBackends({&interpreter::Evaluator::walkerBackendTable()});
            const bool ok = analyzer.analyze(program);
            found.insert(found.end(), analyzer.diagnostics().begin(), analyzer.diagnostics().end());
            if (ok && parseDiagnostics.empty()) {
                const auto literals =
                    validation::validateTaggedLiterals(program, analyzer, options.moduleRoots);
                found.insert(found.end(), literals.begin(), literals.end());
            }
        }
    } catch (const std::exception& e) {
        semantic::Diagnostic failed;
        failed.level = semantic::Diagnostic::Level::Error;
        failed.message = e.what();
        failed.location = SourceLocation{path, 1, 1};
        found.push_back(std::move(failed));
    }
    session->lastCheck = diagnostics::diagnosticsJson(found);
    return settled(session->lastCheck.c_str());
}

// Tab completion through the same analysis main.cxx's REPLs and the LSP use
// (kex::semantic::completeAt): the line is spliced into the session's program
// — its definitions, then `main do` with its bindings replayed — so the
// receiver of `x.` is typed rather than guessed. `line` is the current input
// line, `start` where the word being completed begins (as GNU readline's own
// word-break scan would find it — web/index.html ports that scan to JS using
// the break-char set main.cxx configures), and `text` the word up to the
// cursor. Each result is a whole replacement for that word, one per line. The
// check expands the session's `compiled do` blocks, which runs Kex code:
// hence settled. The pointer is the session's, valid until its next complete.
EMSCRIPTEN_KEEPALIVE
const char*
kex_repl_complete(KexReplSession* session, const char* lineIn, int start, const char* textIn) {
    using namespace kex;

    std::string line(lineIn ? lineIn : "");
    std::string text(textIn ? textIn : "");
    const auto wordStart = std::min(static_cast<size_t>(std::max(start, 0)), line.size());
    // Checked as the wasm REPL runs an input: parsed, expanded and analyzed,
    // with the modules it names.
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
        options.interfaces = &replInterfaces();
        compiled::expand(*program, diagnostics, options);
        mergeNamedModules(*program);
        auto analyzer = std::make_shared<semantic::Analyzer>(&replInterfaces());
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
    return settled(session->lastCompletions.c_str());
}

} // extern "C"
