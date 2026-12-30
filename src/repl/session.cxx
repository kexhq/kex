// The two REPLs (`kex -i`, the BEAM one, and `kex -R -i`, the tree-walker's):
// reading an input, classifying it, checking it against the session, and
// running it. Moved out of main.cxx; the build services they share with the
// compile commands are declared in driver/build_support.hxx.
#include "../beam/kexi_registry.hxx"
#include "../common/name_case.hxx"
#include "../common/color.hxx"
#include "../interpreter/evaluator.hxx"
#include "../hir/hir.hxx"
#include "../hir/repl_input.hxx"
#include "../ir/emit_core.hxx"
#include "../ir/lower.hxx"
#include "../lexer/lexer.hxx"
#include "../module/discovery.hxx"
#include "../parser/parser.hxx"
#include "../semantic/analyzer.hxx"
#include "../semantic/module_rules.hxx"
#include "../semantic/symbol_info.hxx"
#include "../common/runtime_dir.hxx"
#include "../driver/dependencies.hxx"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>
#ifndef __EMSCRIPTEN__
#include <cerrno>
#include <csignal>
#include <unistd.h>
#endif
#include "../common/diagnostics.hxx"
#include "../common/file_io.hxx"
#include "../common/prelude_loader.hxx"
#include "../common/process.hxx"
#include "../common/repl_commands.hxx"
#include "../help/api_help.hxx"
#include "../help/describe.hxx"
#include "../semantic/completion_at.hxx"
#include <functional>
#include "../driver/build_ir.hxx"
#include "../driver/build_support.hxx"
#include "../module/resolver.hxx"
#include "../pass/options.hxx"
#include <set>
#include "input.hxx"
#include "session.hxx"

using kex::prebuiltRuntimeBeamDir;
using kex::readFile;
using kex::driver::g_dependencyFailureThrows;
using kex::driver::LoadedDep;
using kex::driver::sourceModulesNamedBy;
using kex::process::BeamVm;
using kex::process::VmReply;

// An error as the REPL prints it: a diagnostic with its code, otherwise the
// exception's message, both colored like the compiler's (kexhq/kex#656).
static auto replErrorText(const std::exception& e) -> std::string {
    return kex::diagnostics::formatBriefException(e, "  ");
}

// The type the REPL echoes after an input whose last statement is `last`: a
// `let` or `var` shows the type its name is bound to, the declared one when
// written (`let o: Integer? = None` is an `Integer?`, though `None` alone
// checks as a bare `Optional`), an assignment its value's, anything else its
// own. Nothing when the checker's answer is not fully known; the value then
// names its own type.
static auto echoedTypeOf(const kex::semantic::Analyzer& analyzer, const kex::ast::Expr& last)
    -> std::optional<std::string> {
    // `LetExpr` and `VarExpr` alike: a pattern, a value.
    const auto boundTypeOf = [&](const auto& binding) -> std::optional<std::string> {
        if (binding.pattern) {
            if (auto bound = displayBindingTypeOf(analyzer, *binding.pattern)) {
                return bound;
            }
        }
        return displayTypeOf(analyzer, binding.value.get());
    };
    if (const auto* binding = std::get_if<kex::ast::LetExpr>(&last.kind);
        binding && binding->value) {
        return boundTypeOf(*binding);
    }
    if (const auto* binding = std::get_if<kex::ast::VarExpr>(&last.kind);
        binding && binding->value) {
        return boundTypeOf(*binding);
    }
    if (const auto* assigned = std::get_if<kex::ast::AssignExpr>(&last.kind);
        assigned && assigned->value) {
        return displayTypeOf(analyzer, assigned->value.get());
    }
    return displayTypeOf(analyzer, &last);
}

// Why a /load failed, after "was not loaded: ": a diagnostic with its code,
// otherwise the message as it is.
static auto replLoadFailure(const std::exception& e) -> std::string {
    if (dynamic_cast<const kex::semantic::DiagnosticError*>(&e) ||
        dynamic_cast<const kex::diag::CodedError*>(&e)) {
        return replErrorText(e);
    }
    return kex::diagnostics::colorizeMessage(e.what());
}

// The file the BEAM REPL names the program an input runs as: the session's
// definitions, `main`, its replayed bindings and the input. A runtime error
// carries a position in it, line 25 for the first line typed after a long
// definition, which `ReplSourceMap` turns back into one in what was typed.
static constexpr const char* kReplSessionFile = "<repl session>";

// Where the code typed at a BEAM REPL sits in that program: the input as
// `<repl>`, each definition the session keeps as `<repl:name>`, lines counted
// from their own first line. Whatever else is there (the replayed bindings,
// the `IO.inspect` the input is wrapped in) was never typed, so a position in
// it is left out rather than shown as a line nobody wrote.
struct ReplSourceMap {
    struct Span {
        int firstLine = 0;
        int lines = 0;
        int firstColumn = 1; // the column the span's first line starts at
        std::string file;
    };
    std::vector<Span> spans;

    // The 1-based line and column of byte `at` of `source`.
    static auto positionOf(const std::string& source, size_t at) -> std::pair<int, int> {
        const auto line =
            1 + static_cast<int>(std::count(source.begin(), source.begin() + at, '\n'));
        const auto lineStart = source.rfind('\n', at == 0 ? 0 : at - 1);
        const auto column = lineStart == std::string::npos || at == 0
                                ? static_cast<int>(at) + 1
                                : static_cast<int>(at - lineStart);
        return {line, column};
    }
    // `text` is the span's own source, found at byte `at` of `program`.
    auto add(const std::string& program, size_t at, const std::string& text, std::string file)
        -> void {
        const auto [line, column] = positionOf(program, at);
        spans.push_back(
            {line, 1 + static_cast<int>(std::count(text.begin(), text.end(), '\n')), column,
             std::move(file)});
    }
    // `text` with each `<repl session>:line:column: ` rewritten.
    auto rewrite(const std::string& text) const -> std::string {
        const std::string prefix = std::string(kReplSessionFile) + ":";
        std::string out;
        size_t from = 0;
        for (auto at = text.find(prefix); at != std::string::npos; at = text.find(prefix, from)) {
            out += text.substr(from, at - from);
            size_t end = at + prefix.size();
            const auto number = [&](int& value) {
                const auto start = end;
                while (end < text.size() && std::isdigit(static_cast<unsigned char>(text[end]))) {
                    end++;
                }
                if (end == start || end - start > 9) {
                    return false;
                }
                value = std::stoi(text.substr(start, end - start));
                return true;
            };
            int line = 0;
            int column = 0;
            if (!number(line) || end >= text.size() || text[end] != ':' ||
                (++end, !number(column))) {
                out += prefix;
                from = at + prefix.size();
                continue;
            }
            if (text.compare(end, 2, ": ") == 0) {
                end += 2;
            }
            for (const auto& span : spans) {
                if (line >= span.firstLine && line < span.firstLine + span.lines) {
                    const int own = line - span.firstLine + 1;
                    const int ownColumn = own == 1 ? column - span.firstColumn + 1 : column;
                    out += span.file + ":" + std::to_string(own) + ":" +
                           std::to_string(std::max(ownColumn, 1)) + ": ";
                    break;
                }
            }
            from = end;
        }
        return out + text.substr(from);
    }
};

// An input checked as the last statement of the session's program, and not
// run: what `/type` and `/help` answer from (kexhq/kex#728, #729). The
// analysis points into the program, so both are kept.
struct ReplProbe {
    std::unique_ptr<kex::ast::Program> program;
    std::unique_ptr<kex::semantic::Analyzer> analyzer;
    const kex::ast::Expr* expr = nullptr;
};

// `source` is the session program with the input last in its `main`;
// `prepare` merges in what the session reads from disk, as an input's check
// does, and answers what the session checks against. Throws on a syntax
// error in the input.
struct ReplCheckContext {
    const kex::semantic::ImportedInterfaces* interfaces;
    // The providers lowering would see (`setLinkedModules`), when the session
    // has its own.
    std::optional<std::set<std::string>> providers;
};
static auto checkReplProbe(
    const std::string& input,
    const std::string& source,
    const std::function<ReplCheckContext(kex::ast::Program&)>& prepare) -> ReplProbe {
    {
        // The input on its own first, so its syntax error is reported as an
        // evaluated line's would be.
        kex::Lexer lexer("main do\n" + input + "\nend\n");
        kex::Parser parser(lexer.tokenizeAll());
        parser.parseProgram();
        kex::diagnostics::throwOnParseErrors(parser);
    }
    ReplProbe probe;
    kex::Lexer lexer(source, "<repl>");
    kex::Parser parser(lexer.tokenizeAll(), "<repl>");
    probe.program = std::make_unique<kex::ast::Program>(parser.parseProgram());
    kex::diagnostics::throwOnParseErrors(parser);
    const auto context = prepare(*probe.program);
    probe.analyzer = std::make_unique<kex::semantic::Analyzer>(context.interfaces);
    if (context.providers) {
        probe.analyzer->setLinkedModules(*context.providers);
    }
    // The names each expression uses, which tell a binding from a function.
    probe.analyzer->setIndexesNames(true);
    probe.analyzer->analyze(*probe.program);
    for (auto item = probe.program->items.rbegin(); item != probe.program->items.rend(); ++item) {
        if (const auto* main = std::get_if<std::unique_ptr<kex::ast::MainBlock>>(&*item);
            main && *main && !(*main)->body.empty()) {
            probe.expr = replLastStatement(**main);
            break;
        }
    }
    return probe;
}

// `/type <expr>` and `/help <name>`, for either REPL: `probe` checks an input
// in the session, and `definitions` is the session's own declarations (what
// `/help` documents besides the standard library).
static auto showReplDeclared(const std::string& name) -> void {
    std::cout << kex::color::apply(kex::color::gray) << "=> "
              << kex::color::apply(kex::color::reset) << "declared " << name << "\n";
}

// Throws the error a signature entered alone has, after the session's
// `definitions`. That its function is missing is none: it comes with a later
// input. Nor is what an earlier function of that name makes of it.
static auto checkReplSignature(
    const std::string& definitions,
    const std::string& signature,
    const std::function<ReplCheckContext(kex::ast::Program&)>& prepare) -> void {
    kex::Lexer lexer(definitions + signature + "\n", "<repl>");
    kex::Parser parser(lexer.tokenizeAll(), "<repl>");
    auto program = parser.parseProgram();
    kex::diagnostics::throwOnParseErrors(parser);
    const auto context = prepare(program);
    kex::semantic::Analyzer analyzer(context.interfaces);
    if (context.providers) {
        analyzer.setLinkedModules(*context.providers);
    }
    analyzer.analyze(program);
    const auto above = std::count(definitions.begin(), definitions.end(), '\n');
    for (auto diagnostic : analyzer.diagnostics()) {
        if (diagnostic.level == kex::semantic::Diagnostic::Level::Error &&
            diagnostic.location.file == "<repl>" && diagnostic.location.line > above &&
            diagnostic.code != kex::diag::Code::SignatureUndefined) {
            diagnostic.location.line -= static_cast<int>(above);
            throw kex::semantic::DiagnosticError(diagnostic);
        }
    }
}

static auto runReplInfoCommand(
    kex::ReplCommandKind kind,
    const std::string& argument,
    const std::function<ReplProbe(const std::string&)>& probe,
    const std::vector<std::pair<std::string, std::string>>& definitions) -> void {
    if (argument.empty()) {
        std::cerr << "  /type takes an expression: /type List.first\n";
        return;
    }
    try {
        const auto checked = probe(argument);
        if (!checked.expr) {
            std::cerr << "  " << kex::diagnostics::formatBriefError("nothing to check") << "\n";
            return;
        }
        if (kind == kex::ReplCommandKind::Type) {
            kex::help::printReplType(
                argument, *checked.analyzer, *checked.expr, std::cout, std::cerr);
            return;
        }
        kex::help::ApiIndex session;
        for (const auto& [path, source] : definitions) {
            try {
                session.addSource(path, source, "");
            } catch (...) {
                // A file changed on disk since it was loaded: its own docs go.
            }
        }
        kex::help::printReplNameHelp(
            argument, *checked.analyzer, *checked.expr,
            {&session, &kex::help::standardLibraryIndex()}, std::cout, std::cerr);
    } catch (const std::exception& e) {
        std::cerr << "  " << replErrorText(e) << "\n";
    }
}
// The BEAM REPL (`kex -i`, and `kex -c --run` without a file): every input is
// lowered and evaluated in a long-lived BEAM VM. One session: that VM, and
// everything defined in it so far.
class BeamReplSession {
public:
    BeamReplSession(bool skipPrelude, bool inspect, std::vector<std::string> beamDirs)
        : m_skipPrelude(skipPrelude), m_inspect(inspect), m_beamDirs(std::move(beamDirs)) {}
    auto run() -> int;

private:
    bool m_skipPrelude;
    // Whether an input's value is echoed as `=> value` (off: `--no-inspect`).
    bool m_inspect;
    // A line of `--init` or `--using` is not echoed: nobody typed it.
    auto inspects() const -> bool {
        return m_inspect && !g_replLineFromScript;
    }
    // Directories of compiled modules the session starts on (`--beam-dir`).
    std::vector<std::string> m_beamDirs;
    // Writable directory for each evaluation's beams, and the prebuilt runtime.
    std::string m_beamDir;
    std::string m_rtPaDir;
    // ONE persistent erl VM for the whole session — driven by
    // runtime/src/kex_repl_driver.erl over stdin/stdout. This is what makes
    // spawned processes and registered names survive across inputs, and turns
    // session recompiles into hot-loads instead of cold re-runs.
    BeamVm m_vm;
    // The handshake's request id while its reply is still to be read: `-e`
    // checks and compiles its line while the VM boots, and reads the reply
    // before its first request (awaitVm).
    std::optional<std::string> m_pendingHandshake;
    // Completion's index (prelude + session) and the one inputs are checked in.
    ReplCompletionBase m_completionBase;
    // Top-level definitions, tracked by name so redefining a function
    // REPLACES its earlier clauses rather than appending duplicates (a
    // stale first clause would otherwise shadow the new one — the
    // "this clause cannot match" BEAM warning). Insertion order kept so
    // independent defs stay in source order.
    std::vector<std::pair<std::string, std::string>> m_topDefs;
    ReplSignatures m_signatures;
    std::string m_localBinds; // let x = ... — re-emitted inside main do each eval
    // Names bound with `var`. They are replayed as `var` (not `let`) so a
    // later line may reassign or `!`-mutate them, and every evaluation stores
    // them back into the process dictionary so those mutations survive.
    std::vector<std::string> m_mutableBinds;
    // Original local binding sources retained for semantic replay. Runtime
    // replay uses process-dictionary lookups, which intentionally erase the
    // source type and therefore cannot enforce typestate by itself.
    std::vector<std::pair<std::string, std::string>> m_beamSemanticBinds;
    std::vector<ReplSessionWith> m_sessionWiths;
    // Each input's session module gets a name of its own. Reloading one stable
    // name on every input meant the BEAM purged the version two inputs back —
    // killing any process spawned there that was still blocked in `receive`,
    // and turning every fun created there into a badfun.
    int m_sessionVersion = 0;
    // The Core Erlang last loaded for each companion module (a `module`
    // defined in the session). One is reloaded only when its code changed,
    // so its processes are purged only by redefinition, as in Erlang.
    std::map<std::string, std::string> m_loadedCompanionCore;
    std::vector<std::string> m_loadedBeamFiles; // .kex paths loaded via /load
    // Where a module's `using`s are found (see `run`), and those roots minus
    // the standard library's.
    std::vector<std::string> m_replRoots;
    std::vector<std::string> m_replProjectRoots;
    kex::beam::KexiRegistry m_kexiRegistry;
    // The modules of the units the session has: the opt-in standard library
    // modules it has used, each compiled apart as a build of a file compiles
    // it, loaded into the VM and described to the checker by its own
    // interface (`buildStdlibUnits`), and those of the `--beam-dir`s.
    std::set<std::string> m_unitModules;
    // Those units as one package, every module of them a provider, as a
    // build declares its own units: a type's `make` functions reach the
    // session only through a package that says so.
    kex::module::PackageMetadata m_unitPackage{.id = "kex.repl.stdlib"};
    // The prelude's interfaces with those units' laid over them, once there
    // are any.
    std::optional<kex::semantic::ImportedInterfaces> m_sessionInterfaces;
    // The providers those units and the prelude offer, which the checker
    // counts a call's among as lowering will (`setLinkedModules`).
    std::optional<std::set<std::string>> m_sessionProviders;
    // The prelude's record layouts and variant tags, then those of the units
    // the session has, which an input constructs and matches.
    std::vector<kex::ir::ExternalRecordLayout> m_sessionLayouts = loadPreludeRecordLayouts();
    std::vector<kex::ir::ExternalVariantTag> m_sessionVariants = loadPreludeVariantTags();
    auto linkSession(kex::semantic::Analyzer& analyzer) const -> void {
        if (m_sessionProviders) {
            analyzer.setLinkedModules(*m_sessionProviders);
        }
    }

    auto sessionInterfaces() const -> const kex::semantic::ImportedInterfaces* {
        return m_sessionInterfaces ? &*m_sessionInterfaces : &preludeSemanticInterfaces();
    }
    // The providers an input lowers against: the prebuilt prelude's, and the
    // units loaded into the session.
    auto sessionExternals() const -> kex::ir::ExternalModules {
        if (m_unitModules.empty()) {
            return kex::ir::mergeExternalModules(
                preludeExternalModules(), m_kexiRegistry.buildExternalModules());
        }
        return kex::build::unitExternalModules(m_kexiRegistry);
    }
    // Compiles the opt-in standard library modules `program` names that the
    // session has not compiled yet, and loads them.
    auto buildStdlibUnits(const kex::ast::Program& program) -> void;
    // Adds a unit's modules to the session's package of units, as providers,
    // and to the modules it has: a name in it is not compiled again.
    auto provide(const std::string& unitId, const std::vector<std::string>& names) -> void;
    // Declares that package and lays its units' interfaces over the
    // prelude's, for the checker and for lowering.
    auto joinUnits() -> void;
    // Loads the interface of every compiled unit in the `--beam-dir`s; their
    // code is on the VM's path. False when one could not be loaded, having
    // said why.
    auto loadBeamDirs() -> bool;
    // Compiles one emitted module in the VM and loads it; false when it did
    // not build, having said why.
    auto compileInVm(const kex::ir::EmitResult& module) -> bool;
    // Reads the handshake's reply if it is still pending: whether the VM
    // started. Prints its OTP line in an interactive session.
    auto awaitVm() -> bool;
    // A driver request once the VM has answered its handshake; `eof` if it
    // never did.
    auto request(const std::string& verb, const std::string& payload = "") -> VmReply;

    auto isMutableBind(const std::string& name) const -> bool {
        return std::find(m_mutableBinds.begin(), m_mutableBinds.end(), name) !=
               m_mutableBinds.end();
    }
    // Prepends the loaded files' declarations (and `extra`, a file being
    // `/load`-ed) to a checker program, then the project modules they and the
    // input use. Installed stdlib modules stay external: each is compiled
    // apart and checked against by its interface, as in a build of a file;
    // their source would shadow that interface.
    auto mergeLoadedForCheck(kex::ast::Program& program, const std::string& extra = {}) -> void {
        auto files = m_loadedBeamFiles;
        if (!extra.empty()) {
            files.push_back(extra);
        }
        prependDeclarationsOf(program, files);
        buildStdlibUnits(program);
        mergeSourceModules(program);
        // Again, now that the project modules are in: one may use an opt-in
        // module the input never names (Harmat's `DateTime`), and it ran into
        // `undef` until a later input named that module itself.
        buildStdlibUnits(program);
    }
    // Merges in the source of the modules `program` uses, but not of one a
    // unit of the session has: that is used as compiled rather than found
    // again under the source roots, whether a `using` or a qualified name
    // asks for it. In Slick, `DB.Store` comes from ebin/, not from its file
    // expanded and compiled once more on every input.
    auto mergeSourceModules(kex::ast::Program& program) const -> void {
        resolveBeamDeps(
            program, m_replProjectRoots, sessionInterfaces(), sourceModulesNamedBy(program),
            [this](const std::string& name) { return hasUnitOf(name); });
    }
    // Whether a unit of the session has the module `name` is in. A name may
    // be a type in a module (`DB.Store.StoreConnection`), so the module is
    // any of its prefixes.
    auto hasUnitOf(std::string name) const -> bool {
        while (!m_unitModules.contains(name)) {
            const auto dot = name.rfind('.');
            if (dot == std::string::npos) {
                return false;
            }
            name.resize(dot);
        }

        return true;
    }
    auto topDefsStr() const -> std::string {
        std::string s;
        for (const auto& [name, source] : m_topDefs) {
            s += source + "\n";
        }
        return s;
    }
    // `/load file`: a compiled `.beam` joins through its KexI, a `.kex` file
    // once it parses and checks with the session.
    auto load(const std::string& filePath) -> ReplStep;
    // Evaluates one complete input (`source`, read as `shape`) in the session,
    // `pendingWith` being a `/with` waiting for its value to evaluate.
    auto evaluate(
        const std::string& source,
        const ReplInput& shape,
        const std::optional<ReplSessionWith>& pendingWith) -> ReplStep;
    auto define(const std::string& source) -> void;
    // Each name a pattern binds, typed: `probeHead` is the checked program up
    // to the input (definitions, `main do`, replayed bindings), `withClose` what
    // closes it after (kexhq/kex#575).
    auto typesOfPatternNames(
        const std::string& probeHead,
        const std::string& source,
        const std::string& withClose,
        const std::vector<std::string>& names) -> std::map<std::string, std::string>;
    auto loadModules(const std::vector<kex::ir::EmitResult>& results) -> bool;
};

auto runBeamRepl(bool skipPrelude, bool inspect, const std::vector<std::string>& beamDirs) -> int {
    BeamReplSession session(skipPrelude, inspect, beamDirs);
    return session.run();
}

auto BeamReplSession::load(const std::string& filePath) -> ReplStep {
    if (!fileExists(filePath)) {
        std::cerr << "  /load: file not found: " << filePath << "\n";
        return ReplStep::Next;
    }

    // Compiled .beam/.kx.beam: load via KexI registry + hot-load into VM
    bool isBeam = (filePath.size() > 5 && filePath.substr(filePath.size() - 5) == ".beam");
    if (isBeam) {
        auto absPath = std::filesystem::weakly_canonical(filePath).string();
        auto errors = m_kexiRegistry.loadUnit(absPath);
        if (!errors.empty()) {
            for (const auto& err : errors) {
                std::cerr << "  /load: " << err.message << "\n";
            }
            return ReplStep::Next;
        }
        auto* unit = m_kexiRegistry.getUnit(m_kexiRegistry.lastLoadedEntryAtom());
        if (!unit) {
            std::cerr << "  /load: internal error\n";
            return ReplStep::Next;
        }
        // Hot-load each module into the running BEAM VM using the
        // VM's "load" protocol command.
        bool loadOk = true;
        for (const auto& mod : unit->modules) {
            if (!request("load", mod.beamAtom + " " + mod.beamPath).ok()) {
                std::cerr << "  /load: failed to hot-load " << mod.beamAtom << "\n";
                loadOk = false;
                break;
            }
        }
        if (!loadOk) {
            return ReplStep::Next;
        }

        auto displayExpr = m_kexiRegistry.generateDisplayRegistration(*unit);
        if (!displayExpr.empty()) {
            request("exec", displayExpr);
        }

        auto stubs = m_kexiRegistry.generateCompletionStubs(*unit);
        if (!stubs.empty()) {
            try {
                const auto name = "<kexi:" + m_kexiRegistry.lastLoadedEntryAtom() + ">";
                m_completionBase.loaded[name] = kex::semantic::symbolsOfSource(name, stubs, {});
            } catch (...) {}
        }

        std::cout << "  loaded " << filePath;
        if (unit->modules.size() > 1) {
            std::cout << " (" << unit->modules.size() << " modules)";
        }
        std::cout << "\n";
        return ReplStep::Next;
    }

    // Source .kex file: validate syntax and register for session build
    try {
        auto src = readFile(filePath);
        kex::Lexer lex(std::move(src), filePath);
        kex::Parser parser(lex.tokenizeAll(), filePath);
        parser.parseProgram();
        kex::diagnostics::throwOnParseErrors(parser);
    } catch (const std::exception& e) {
        std::cerr << "  /load: " << filePath << " was not loaded: " << replLoadFailure(e) << "\n";
        return ReplStep::Next;
    }
    // Checked with the session and the modules it uses before it joins:
    // a file that does not check is refused here, rather than kept and
    // replayed into every later input, each of which then failed with
    // its error.
    try {
        kex::Lexer checkLexer(topDefsStr() + "main do\nend\n", "<repl>");
        kex::Parser checkParser(checkLexer.tokenizeAll(), "<repl>");
        auto checkProgram = checkParser.parseProgram();
        expandReplProgram(checkProgram);
        mergeLoadedForCheck(checkProgram, filePath);
        kex::semantic::Analyzer checkAnalyzer(sessionInterfaces());
        linkSession(checkAnalyzer);
        if (!checkAnalyzer.analyze(checkProgram)) {
            for (const auto& diagnostic : checkAnalyzer.diagnostics()) {
                if (diagnostic.level == kex::semantic::Diagnostic::Level::Error) {
                    throw kex::semantic::DiagnosticError(diagnostic);
                }
            }
            throw std::runtime_error("semantic analysis failed");
        }
    } catch (const std::exception& e) {
        std::cerr << "  /load: " << filePath << " was not loaded: " << replLoadFailure(e) << "\n";
        if (g_replLineFromScript) {
            g_replScriptFailed = true;
            return ReplStep::Stop;
        }
        return ReplStep::Next;
    }
    m_loadedBeamFiles.push_back(filePath);
    std::cout << "  loaded " << filePath << "\n";
    return ReplStep::Next;
}

// A definition (`let f(...)`, a record, a module, ...): checked against the
// session's definitions, then kept, replacing an earlier one of that name.
auto BeamReplSession::define(const std::string& source) -> void {
    // Validate by parsing against accumulated defs.
    std::string check = topDefsStr() + source + "\n";
    kex::Lexer lexer(check);
    auto tokens = lexer.tokenizeAll();
    kex::Parser parser(std::move(tokens));
    parser.parseProgram();
    kex::diagnostics::throwOnParseErrors(parser);

    std::string fname = replDefinitionName(source);
    const auto previousTopDefs = m_topDefs;

    // A new clause of a function already defined EXTENDS it; anything
    // else replaces what was there. Redefinition still takes effect
    // (last def wins) because a clause whose parameter patterns match
    // an existing one overwrites that clause rather than being added
    // beside it — otherwise the stale clause would shadow the new one
    // and BEAM would warn that it cannot match.
    auto existing = std::find_if(
        m_topDefs.begin(), m_topDefs.end(), [&](const auto& p) { return p.first == fname; });
    if (existing != m_topDefs.end() && replClauseHead(source)) {
        existing->second = replAddClause(existing->second, source).source;
    } else {
        m_topDefs.erase(
            std::remove_if(
                m_topDefs.begin(), m_topDefs.end(),
                [&](const auto& p) { return p.first == fname; }),
            m_topDefs.end());
        m_topDefs.push_back({fname, source});
    }

    // A parse is not enough: a definition the checker rejects (a pure
    // `let` that receives, say) was kept anyway, and every later input
    // — which replays all definitions — then failed with its error.
    // Any failure here restores the earlier definitions, including a
    // dependency that cannot be loaded (thrown from mergeLoadedForCheck).
    try {
        const auto checkSource = topDefsStr() + "main do\nend\n";
        kex::Lexer checkLexer(checkSource, "<repl>");
        kex::Parser checkParser(checkLexer.tokenizeAll(), "<repl>");
        auto checkProgram = checkParser.parseProgram();
        expandReplProgram(checkProgram);
        mergeLoadedForCheck(checkProgram);
        kex::semantic::Analyzer checkAnalyzer(sessionInterfaces());
        linkSession(checkAnalyzer);
        if (!checkAnalyzer.analyze(checkProgram)) {
            bool waiting = false;
            for (const auto& diagnostic : checkAnalyzer.diagnostics()) {
                if (diagnostic.level != kex::semantic::Diagnostic::Level::Error) {
                    continue;
                }
                // `let fact(0) = 1` waits for its other clauses, entered next.
                // Refused, it left `let fact(n) = n * fact(n - 1)` without its
                // base case, and `fact(5)` never returned.
                if (diagnostic.code == kex::diag::Code::UncoveredClauses) {
                    waiting = true;
                    continue;
                }
                throw kex::semantic::DiagnosticError(diagnostic);
            }
            if (!waiting) {
                throw std::runtime_error("semantic analysis failed");
            }
        }
        // A `using` of a module no source root holds and no interface
        // describes is refused, as a file's is (KEXEM-0009). The analyzer
        // claims a module missing only in its entry files, and the session's
        // are not named as such: `using Com` was kept, and replayed with
        // every later input (kexhq/kex#892).
        for (const auto& diagnostic : kex::semantic::findModuleRuleViolations(
                 checkProgram, sessionInterfaces(), nullptr, {"<repl>"})) {
            if (diagnostic.code == kex::diag::Code::ModuleNotFoundInSourceRoots) {
                throw kex::semantic::DiagnosticError(diagnostic);
            }
        }
    } catch (...) {
        m_topDefs = previousTopDefs;
        throw;
    }

    // `using M` is an import, not a definition — it is kept in m_topDefs
    // so it persists across inputs, but saying "defined M" is wrong.
    if (!inspects()) {
        return;
    }
    const bool isImport = source.rfind("using ", 0) == 0;
    std::cout << kex::color::apply(kex::color::gray) << "=> "
              << kex::color::apply(kex::color::reset) << (isImport ? "using " : "defined ") << fname
              << "\n";
}

// Compiles and hot-loads each module in the persistent VM, which is the VM
// that will run the code anyway. This used to fork an `erlc` per module and
// load the .beam it wrote: a whole BEAM starting up to compile one small
// module, ~150 ms a line, which a sampling profile put at 93% of this REPL's
// wall time (kexhq/kex#318). Companion modules go first, in reverse: the
// session entry can then call their functions the moment it is loaded
// itself. False when one did not build, having said why.
auto BeamReplSession::typesOfPatternNames(
    const std::string& probeHead,
    const std::string& source,
    const std::string& withClose,
    const std::vector<std::string>& names) -> std::map<std::string, std::string> {
    std::map<std::string, std::string> types;
    std::string probes;
    for (const auto& name : names) {
        probes += "  " + name + "\n";
    }
    const auto probeSource = probeHead + "  " + source + "\n" + probes + withClose + "end\n";
    kex::Lexer probeLexer(probeSource, "<repl>");
    kex::Parser probeParser(probeLexer.tokenizeAll(), "<repl>");
    auto probeProgram = probeParser.parseProgram();
    expandReplProgram(probeProgram);
    mergeLoadedForCheck(probeProgram);
    kex::semantic::Analyzer probeAnalyzer(sessionInterfaces());
    linkSession(probeAnalyzer);
    if (!probeAnalyzer.analyze(probeProgram)) {
        return types;
    }
    for (auto item = probeProgram.items.rbegin(); item != probeProgram.items.rend(); ++item) {
        auto* main = std::get_if<std::unique_ptr<kex::ast::MainBlock>>(&*item);
        if (!main || !*main) {
            continue;
        }
        // The probes sit last, inside any `with` the session holds open.
        const auto* body = &(*main)->body;
        while (!body->empty()) {
            if (const auto* with = std::get_if<kex::ast::WithExpr>(&body->back()->kind);
                with && !with->body.empty()) {
                body = &with->body;
            } else {
                break;
            }
        }
        if (body->size() < names.size()) {
            break;
        }
        const auto first = body->size() - names.size();
        for (size_t i = 0; i < names.size(); ++i) {
            if (auto type = displayTypeOf(probeAnalyzer, (*body)[first + i].get())) {
                types[names[i]] = *type;
            }
        }
        break;
    }
    return types;
}

auto BeamReplSession::loadModules(const std::vector<kex::ir::EmitResult>& results) -> bool {
    bool loaded = true;
    std::vector<std::pair<std::string, std::string>> newlyLoaded;
    for (auto it = results.rbegin(); it != results.rend(); ++it) {
        if (it != std::prev(results.rend())) {
            auto previous = m_loadedCompanionCore.find(it->moduleName);
            if (previous != m_loadedCompanionCore.end() && previous->second == it->source) {
                continue;
            }
        }
        std::string corePath = m_beamDir + "/" + it->moduleName + ".core";
        std::ofstream cf(corePath);
        if (!cf) {
            std::cerr << "  error: cannot write " << corePath << "\n";
            loaded = false;
            break;
        }
        cf << it->source;
        cf.close();

        // Whatever the compiler had to say arrives above the sentinel;
        // it is the only account of WHY a module did not build, so it
        // reaches the terminal rather than being dropped.
        auto compiled = request("compile", corePath);
        const std::string& diagnostics = compiled.output;
        std::filesystem::remove(corePath);
        // A successful compile prints nothing, so what arrived here is
        // output a spawned process wrote after the previous input's
        // sentinel — it was dropped, losing a child's first printLine.
        if (compiled.ok()) {
            std::cout << diagnostics;
        }
        if (!compiled.ok()) {
            if (!diagnostics.empty()) {
                std::cerr << diagnostics;
            }
            loaded = false;
            break;
        }
        if (it != std::prev(results.rend())) {
            newlyLoaded.emplace_back(it->moduleName, it->source);
        }
    }
    for (auto& [name, core] : newlyLoaded) {
        m_loadedCompanionCore[name] = std::move(core);
    }
    return loaded;
}

auto BeamReplSession::awaitVm() -> bool {
    if (!m_pendingHandshake) {
        return m_vm.pid != -1;
    }
    auto info = vmReceive(m_vm, *m_pendingHandshake);
    m_pendingHandshake.reset();
    // The VM died before answering the first handshake — an OTP too old for
    // the bundled beams (the floor guard has already said so on stderr), a
    // missing runtime module, a broken erl. Without this the REPL prints its
    // banner over the corpse and answers every input with "failed to load
    // session module".
    if (info.status == "eof") {
        m_vm.close();
        std::cerr << "error: the BEAM runtime did not start; cannot run the REPL\n";
        return false;
    }
    auto otpInfo = std::move(info.output);
    while (!otpInfo.empty() && otpInfo.back() == '\n') {
        otpInfo.pop_back();
    }
    if (!otpInfo.empty() && !replScriptOnly()) {
        std::cout << kex::color::apply(kex::color::gray) << otpInfo
                  << kex::color::apply(kex::color::reset) << "\n";
    }

    return true;
}

auto BeamReplSession::request(const std::string& verb, const std::string& payload) -> VmReply {
    if (!awaitVm()) {
        return VmReply{.status = "eof"};
    }

    return vmRequest(m_vm, verb, payload);
}

auto BeamReplSession::compileInVm(const kex::ir::EmitResult& module) -> bool {
    const auto corePath = m_beamDir + "/" + module.moduleName + ".core";
    {
        std::ofstream out(corePath);
        if (!out) {
            std::cerr << "  error: cannot write " << corePath << "\n";
            return false;
        }
        out << module.source;
    }
    auto compiled = request("compile", corePath);
    std::filesystem::remove(corePath);
    if (!compiled.ok()) {
        std::cerr << compiled.output;
        return false;
    }
    std::cout << compiled.output;
    return true;
}

// The standard library modules an input names are compiled as a build of a
// file compiles them: each unit apart, against the prelude's interface and
// the units below it, and from the unit cache when it holds them. Merging
// their source into the session instead gave them a second copy of every
// prelude type they use, which no value of the prelude's matched
// (`Stream.from(0) { ... }.take(5)`).
auto BeamReplSession::buildStdlibUnits(const kex::ast::Program& program) -> void {
    const kex::module::Resolver stdlib(kex::standardLibraryModuleRoots());
    std::string usings;
    // What it imports, and what it names qualified, as a build loads both.
    auto named = sourceModulesNamedBy(program);
    for (auto& name : kex::module::collectUsingModules(program)) {
        named.insert(std::move(name));
    }
    for (const auto& name : named) {
        if (!m_unitModules.contains(name) && stdlib.resolve(name)) {
            usings += "using " + name + "\n";
        }
    }
    if (usings.empty()) {
        return;
    }
    // A program of those `using`s alone, built as a file is: its units below
    // the entry are the modules and everything they reach.
    const auto entryPath = (std::filesystem::path(m_beamDir) / "stdlib_units.kex").string();
    kex::Lexer lexer(usings + "main do\nend\n", entryPath);
    kex::Parser parser(lexer.tokenizeAll(), entryPath);
    auto entry = parser.parseProgram();
    kex::diagnostics::throwOnParseErrors(parser);
    kex::build::Program build(
        entry, {entryPath, m_replRoots, &preludeSemanticInterfaces(), /*checkGates=*/true});
    auto pipeline = kex::build::buildProgramPipeline();
    if (!kex::build::runBuild(build, pipeline, kex::pass::standardCallbacks())) {
        throw std::runtime_error("the standard library modules it uses did not build");
    }
    bool added = false;
    for (auto& unit : build.units) {
        if (unit->isEntry() || !unit->described) {
            continue;
        }
        if (!unit->lowered) {
            throw std::runtime_error(
                "the standard library module " + kex::build::unitName(*unit) + " did not build");
        }
        auto& described = unit->described->unit;
        const auto& names = unit->described->names;
        // A module the session already has came from a `--beam-dir`: a program
        // carries the library modules it uses. The registry knows that unit by
        // its file's atom, not by the module's as here, so it cannot tell.
        const bool provided = std::ranges::all_of(
            names, [&](const std::string& name) { return m_unitModules.contains(name); });
        m_unitModules.insert(names.begin(), names.end());
        if (provided || m_kexiRegistry.isLoaded(described.entryBeamAtom)) {
            continue;
        }
        // Its own module first, then the companions that forward to it.
        for (const auto& module : unit->emitted) {
            if (!compileInVm(module)) {
                throw std::runtime_error(
                    "the standard library module " + module.moduleName + " did not load");
            }
        }
        provide(described.modules.front().chunk.metadata.unitId, names);
        const auto display = m_kexiRegistry.generateDisplayRegistration(described);
        m_kexiRegistry.registerUnit(described);
        if (!display.empty()) {
            request("exec", display);
        }
        added = true;
    }
    if (added) {
        joinUnits();
    }
}

auto BeamReplSession::provide(const std::string& unitId, const std::vector<std::string>& names)
    -> void {
    m_unitPackage.unitIds.push_back(unitId);
    for (const auto& name : names) {
        m_unitModules.insert(name);
        if (std::find(
                m_unitPackage.receiverProviders.begin(), m_unitPackage.receiverProviders.end(),
                name) == m_unitPackage.receiverProviders.end()) {
            m_unitPackage.receiverProviders.push_back(name);
        }
    }
}

auto BeamReplSession::joinUnits() -> void {
    for (const auto& error : m_kexiRegistry.declarePackage(m_unitPackage)) {
        throw std::runtime_error(error.message);
    }
    m_sessionInterfaces = kex::build::overlayDescribedInterfaces(
        &preludeSemanticInterfaces(), m_kexiRegistry.buildSemanticInterfaces(),
        /*reached=*/true);
    m_sessionProviders = providerModules(sessionExternals());
    m_sessionLayouts = loadPreludeRecordLayouts();
    m_sessionVariants = loadPreludeVariantTags();
    addUnitLayouts(
        m_kexiRegistry, unitFunctionOwners(m_kexiRegistry), m_sessionLayouts, m_sessionVariants);
}

auto BeamReplSession::loadBeamDirs() -> bool {
    bool added = false;
    for (const auto& dir : m_beamDirs) {
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec)) {
            std::cerr << "error: --beam-dir: " << dir << ": no such directory\n";
            return false;
        }
        std::vector<std::filesystem::path> beams;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            // The toolchain's own, which a built program carries a copy of
            // (the prelude, the runtime), the session already has.
            const auto own = std::filesystem::path(m_rtPaDir) / entry.path().filename();
            if (entry.path().extension() == ".beam" && !std::filesystem::exists(own, ec)) {
                beams.push_back(entry.path());
            }
        }
        // In one order every time, so a name two units declare resolves alike.
        std::sort(beams.begin(), beams.end());
        for (const auto& beam : beams) {
            const auto path = std::filesystem::weakly_canonical(beam).string();
            if (!kex::beam::isEntryUnit(path)) {
                continue;
            }
            const auto errors = m_kexiRegistry.loadUnit(path);
            if (!errors.empty()) {
                std::cerr << "error: --beam-dir: " << path << ": " << errors.front().message
                          << "\n";
                return false;
            }
            const auto* unit = m_kexiRegistry.getUnit(m_kexiRegistry.lastLoadedEntryAtom());
            std::vector<std::string> names;
            for (const auto& module : unit->modules) {
                // Not a program's entry, which is no module.
                if (!module.chunk.metadata.sourceModule.empty()) {
                    names.push_back(module.chunk.metadata.sourceModule);
                }
            }
            provide(unit->modules.front().chunk.metadata.unitId, names);
            added = true;
        }
    }
    if (!added) {
        return true;
    }
    try {
        joinUnits();
    } catch (const std::exception& e) {
        std::cerr << "error: --beam-dir: " << e.what() << "\n";
        return false;
    }

    return true;
}

auto BeamReplSession::evaluate(
    const std::string& source,
    const ReplInput& shape,
    const std::optional<ReplSessionWith>& pendingWith) -> ReplStep {
    const bool isFuncDef = shape.definition;
    const bool isLocalLet = shape.localBinding;
    const bool isMutableLet = shape.mutableBinding;
    const std::string& letVarName = shape.bindingName;
    const auto& patternLetNames = shape.patternNames;
    const std::vector<std::string> lineBoundNames = shape.boundNames();
    if (const auto declared = replSignatureName(source)) {
        checkReplSignature(topDefsStr(), source, [this](auto& program) {
            expandReplProgram(program);
            mergeLoadedForCheck(program);
            return ReplCheckContext{sessionInterfaces(), m_sessionProviders};
        });
        m_signatures[*declared] = source;
        if (inspects()) {
            showReplDeclared(*declared);
        }
        return ReplStep::Next;
    }
    if (isFuncDef) {
        define(replWithSignature(m_signatures, source));
        m_signatures.erase(replDefinitionName(source));
        return ReplStep::Next;
    }
    // Expression or local let — compile and run on BEAM.
    // For local lets, the current binding is evaluated fresh and
    // stashed in the process dictionary so subsequent evals
    // retrieve it (avoiding re-evaluation of side-effectful
    // expressions like Ets.new).
    throwIfPartialPatternRebind(lineBoundNames, m_beamSemanticBinds);
    std::string semanticBindSource;
    for (const auto& [name, binding] : m_beamSemanticBinds) {
        if (std::find(lineBoundNames.begin(), lineBoundNames.end(), name) == lineBoundNames.end()) {
            semanticBindSource += "  " + binding + "\n";
        }
    }
    const auto withExcept = pendingWith ? pendingWith->capability : std::string();
    const auto withOpen = replWithOpen(m_sessionWiths, withExcept);
    const auto withClose = replWithClose(m_sessionWiths, withExcept);
    auto semanticSource = topDefsStr() + "main do\n" + semanticBindSource + withOpen + "  " +
                          source + "\n" + withClose + "end\n";
    kex::Lexer semanticLexer(semanticSource, "<repl>");
    kex::Parser semanticParser(semanticLexer.tokenizeAll(), "<repl>");
    auto semanticProgram = semanticParser.parseProgram();
    expandReplProgram(semanticProgram);
    // Loaded declarations go BEFORE the replayed main block: the
    // checker registers a module's functions as it checks them, so a
    // module appended after the call site is registered too late and
    // `Loaded.values()` came back untyped — the walker REPL, which
    // prepends the same source, reported `[Integer]` for it while this
    // one fell back to the runtime `[Int]`.
    mergeLoadedForCheck(semanticProgram);
    // Installed stdlib modules already have a typed source interface.
    // Keep them external here: merging their source into the replay
    // would make the local module shell shadow that interface and erase
    // refined results such as FileHandle<CannotRead, CanWrite>.
    kex::semantic::Analyzer semanticAnalyzer(sessionInterfaces());
    linkSession(semanticAnalyzer);
    if (!semanticAnalyzer.analyze(semanticProgram)) {
        for (const auto& diagnostic : semanticAnalyzer.diagnostics()) {
            if (diagnostic.level == kex::semantic::Diagnostic::Level::Error) {
                throw kex::semantic::DiagnosticError(diagnostic);
            }
        }
        throw std::runtime_error("semantic analysis failed");
    }
    if (pendingWith) {
        // The value has to be something `with` accepts for the
        // capability; checked here, before it is kept, so a bad one does
        // not break every input after it.
        const auto withCheck = topDefsStr() + "main do\n" + semanticBindSource + withOpen + "  " +
                               source + "\n  with " + pendingWith->capability + " = " +
                               pendingWith->binding + " do\n    0\n  end\n" + withClose + "end\n";
        kex::Lexer withLexer(withCheck, "<repl>");
        kex::Parser withParser(withLexer.tokenizeAll(), "<repl>");
        auto withProgram = withParser.parseProgram();
        expandReplProgram(withProgram);
        mergeLoadedForCheck(withProgram);
        kex::semantic::Analyzer withAnalyzer(sessionInterfaces());
        linkSession(withAnalyzer);
        if (!withAnalyzer.analyze(withProgram)) {
            for (const auto& diagnostic : withAnalyzer.diagnostics()) {
                if (diagnostic.level == kex::semantic::Diagnostic::Level::Error) {
                    throw kex::semantic::DiagnosticError(diagnostic);
                }
            }
            throw std::runtime_error("semantic analysis failed");
        }
    }
    std::optional<std::string> beamSemanticType;
    for (auto item = semanticProgram.items.rbegin(); item != semanticProgram.items.rend(); ++item) {
        auto* main = std::get_if<std::unique_ptr<kex::ast::MainBlock>>(&*item);
        if (!main || !*main || (*main)->body.empty()) {
            continue;
        }
        beamSemanticType = echoedTypeOf(semanticAnalyzer, *replLastStatement(**main));
        break;
    }
    // A pattern binds several names, each with a type of its own, and the
    // binding's type above is the whole matched value's. Without one each,
    // `let Just(cart) = Shop.Cart.carts.first` replayed `cart` untyped, so
    // the next input's `cart.id` was dispatched by name at run time, where
    // nothing in the session module answered a field of a record no input had
    // named ("Undefined function: id", kexhq/kex#575). The names are read back
    // after the binding and checked once more.
    // An annotation's probe is checked as every input is, with the modules
    // loaded from source roots merged in: refused without them, a binding
    // holding `Shop.Cart.Cart` replayed untyped for the same reason.
    const auto prepareProbe = [this](kex::ast::Program& program) {
        expandReplProgram(program);
        mergeLoadedForCheck(program);
    };
    const auto patternNameTypes =
        patternLetNames.empty() ? std::map<std::string, std::string>{}
                                : typesOfPatternNames(
                                      topDefsStr() + "main do\n" + semanticBindSource + withOpen,
                                      source, withClose, patternLetNames);
    // `--no-inspect`: the value is still computed, just not echoed.
    const auto inspectCall = [&](const std::string& expression) {
        if (!inspects()) {
            return expression;
        }
        if (!beamSemanticType) {
            return "Kex.Intrinsic.IO.inspectRepl(" + expression + ")";
        }
        return "Kex.Intrinsic.IO.inspectTyped(" + expression + ", \"" + *beamSemanticType + "\")";
    };

    // Validate the input on its own before it is wrapped. Wrapping it as
    // `IO.inspect(<source>)` can turn a syntax error into a well-formed
    // argument list — `1,2` became `IO.inspect(1,2)`, which parses as a
    // two-argument call and only failed later on BEAM as an opaque
    // `undef`. Checking it inside a bare `main` is what the walker REPL
    // effectively does, so both report the same syntax error.
    {
        kex::Lexer checkLexer("main do\n" + source + "\nend\n");
        kex::Parser checkParser(checkLexer.tokenizeAll());
        checkParser.parseProgram();
        kex::diagnostics::throwOnParseErrors(checkParser);
    }

    const auto putBack = [](const std::string& name) {
        return "  BEAM.erlang.put(:kexrepl" + name + ", " + name + ")\n";
    };
    // Any line can mutate a `var` from an earlier line — by reassigning
    // it or through a `!` function — so every tracked mutable name is
    // written back, not only the one this line binds.
    std::string mutablePuts;
    for (const auto& name : m_mutableBinds) {
        mutablePuts += putBack(name);
    }

    // `x = v` and `x.foo!(v)` are statements: lowering rejects a `!`
    // receiver that is not a plain binding, and neither node lowers as
    // an expression, so they cannot go inside `IO.inspect(...)`. Run the
    // line as a statement and inspect the variable afterwards.
    std::string mutatedName;
    if (!isLocalLet && !isFuncDef) {
        size_t i = 0;
        while (i < source.size() && (kex::isNameByte(source[i]) || source[i] == '_')) {
            i++;
        }
        const auto head = source.substr(0, i);
        const auto headRest = source.find_first_not_of(" \t", i);
        // `.field` segments after the head: `p.x = v` writes through the
        // head binding, so the operator scan below starts past them.
        // Segments may sit apart (`p . x = 1` lexes the same).
        size_t seg = i;
        while (true) {
            const auto dot = source.find_first_not_of(" \t", seg);
            if (dot == std::string::npos || source[dot] != '.') {
                break;
            }
            auto k = source.find_first_not_of(" \t", dot + 1);
            if (k == std::string::npos || !(kex::isNameByte(source[k]) || source[k] == '_')) {
                break;
            }
            while (k < source.size() && (kex::isNameByte(source[k]) || source[k] == '_')) {
                k++;
            }
            seg = k;
        }
        const auto opPos = source.find_first_not_of(" \t", seg);
        // `n = v` reassigns; so do the compound forms (`n += v`, `n -=
        // v`, `n *= v`, `n /= v`, `n %= v`, `n &&= v`, `n ||= v` — the
        // same set parseAssignment desugars). A compound operator is one
        // token, so its `=` sits directly against it: `n * 2` stays an
        // expression, and `n == v` stays a comparison (kexhq/kex#604).
        const bool reassigns = [&] {
            if (opPos == std::string::npos) {
                return false;
            }
            if (source[opPos] == '=') {
                return opPos + 1 < source.size() && source[opPos + 1] != '=';
            }
            const char op = source[opPos];
            if (op == '+' || op == '-' || op == '*' || op == '/' || op == '%') {
                return opPos + 1 < source.size() && source[opPos + 1] == '=';
            }
            if (op == '&' || op == '|') {
                return opPos + 2 < source.size() && source[opPos + 1] == op &&
                       source[opPos + 2] == '=';
            }
            return false;
        }();
        const bool mutates = headRest != std::string::npos && source[headRest] == '.' &&
                             source.find('!', headRest) != std::string::npos;
        if (!head.empty() && isMutableBind(head) && (reassigns || mutates)) {
            mutatedName = head;
        }
    }

    std::string kexSource;
    if (isLocalLet) {
        std::string puts;
        std::string shown = letVarName;
        std::string bindLine = "  " + source + "\n";
        if (!patternLetNames.empty()) {
            for (const auto& name : patternLetNames) {
                puts += putBack(name);
            }
            // Echo the whole MATCHED value, not the first name bound out of
            // it: the type comes from analysing the binding as a whole, so
            // showing `a` against it printed `1 : (Integer, Integer)`. The
            // right-hand side is bound to a temporary first so it is still
            // evaluated exactly once.
            constexpr const char* matched = "__replMatched";
            auto eq = replBindingEqualsPos(source, 0);
            if (eq != std::string::npos) {
                bindLine = "  let " + std::string(matched) + " =" + source.substr(eq + 1) + "\n" +
                           "  " + source.substr(0, eq + 1) + " " + matched + "\n";
                shown = matched;
            } else {
                shown = patternLetNames.front();
            }
        } else {
            puts = putBack(letVarName);
        }
        // A `/with` value is not echoed: the command answers for itself.
        kexSource = topDefsStr() + "main do\n" + m_localBinds + withOpen + bindLine + puts +
                    mutablePuts + (pendingWith ? "" : "  " + inspectCall(shown) + "\n") +
                    withClose + "end\n";
    } else if (!mutatedName.empty()) {
        kexSource = topDefsStr() + "main do\n" + m_localBinds + withOpen + "  " + source + "\n" +
                    mutablePuts + "  " + inspectCall(mutatedName) + "\n" + withClose + "end\n";
    } else {
        kexSource = topDefsStr() + "main do\n" + m_localBinds + withOpen + "  " +
                    inspectCall(source) + "\n" + mutablePuts + withClose + "end\n";
    }

    ReplSourceMap sourceMap;
    {
        size_t at = 0;
        for (const auto& [name, definition] : m_topDefs) {
            sourceMap.add(kexSource, at, definition, "<repl:" + name + ">");
            at += definition.size() + 1;
        }
        // A destructuring `let` runs rearranged, so only its pattern's line is
        // found as typed; its positions are then left out.
        if (const auto input = kexSource.find(source, at); input != std::string::npos) {
            sourceMap.add(kexSource, input, source, "<repl>");
        }
    }
    kex::Lexer lexer(kexSource, kReplSessionFile);
    auto tokens = lexer.tokenizeAll();
    kex::Parser parser(std::move(tokens), kReplSessionFile);
    auto program = parser.parseProgram();
    kex::diagnostics::throwOnParseErrors(parser);
    expandReplProgram(program);
    // Merge non-MainBlock items from files loaded via /load so their
    // definitions (function defs, make blocks, records, types) are
    // visible to every subsequent REPL input. Re-read on each session
    // build so the current on-disk version is always used.
    for (const auto& f : m_loadedBeamFiles) {
        try {
            for (auto& item : declarationsOf(f)) {
                program.items.push_back(std::move(item));
            }
        } catch (...) {
            // Syntax errors in a loaded file were caught by /load; if the
            // file changed underneath us, just skip it this round.
        }
    }
    // Source-module imports in a REPL expression need the same
    // dependency expansion as `kex -R file.kex`, for both `using` and
    // qualified access such as `Units.SI.Meter`. A standard library module
    // is not merged in: it was compiled apart, as for the input's check.
    buildStdlibUnits(program);
    mergeSourceModules(program);
    auto extMods = sessionExternals();
    kex::semantic::Analyzer replAnalyzer(sessionInterfaces());
    replAnalyzer.setLinkedModules(providerModules(extMods));
    replAnalyzer.analyze(program);
    // All of the checker's answers, `Type.of` included: without them
    // `Type.of(someFunction)` fell back to the runtime, which lowered
    // the bare function name to an unbound Core Erlang variable and
    // failed to compile.
    const kex::hir::Program hir(program, replAnalyzer);
    auto irModules = kex::ir::lowerModules(
        program, "kex_repl_session_" + std::to_string(++m_sessionVersion),
        {.externals = extMods.nameToAtom.empty() ? nullptr : &extMods,
         .externalRecords = &m_sessionLayouts,
         .externalVariants = &m_sessionVariants,
         .hir = &hir});
    auto results = kex::ir::emitModules(irModules);
    const auto& result = results.front();

    const bool loaded = loadModules(results);
    if (!loaded) {
        std::cerr << "  " << kex::color::apply(kex::color::red)
                  << "error:" << kex::color::apply(kex::color::reset)
                  << " failed to load session module\n";
        if (g_replLineFromScript) {
            g_replScriptFailed = true;
            return ReplStep::Stop;
        }
        return ReplStep::Next;
    }
    auto evaluated = request("eval", result.moduleName);
    std::cout << sourceMap.rewrite(evaluated.output) << std::flush;
    if (!evaluated.ok()) {
        // What the input printed before it failed stays above the error, as
        // in a file run, rather than after `error:` as if it were the error.
        std::cerr << "  " << kex::color::apply(kex::color::red)
                  << "error:" << kex::color::apply(kex::color::reset) << " "
                  << sourceMap.rewrite(evaluated.error);
        // A boot line that fails at run time must not leave a
        // half-booted session behind its prompt (kexhq/kex#549).
        if (g_replLineFromScript) {
            g_replScriptFailed = true;
            return ReplStep::Stop;
        }
    }

    if (isLocalLet && evaluated.ok()) {
        const auto equals = source.find('=');
        const auto rhs = equals == std::string::npos ? std::string::npos
                                                     : source.find_first_not_of(" \t", equals + 1);
        // A lambda literal is replayed from its source rather than read
        // back from the process dictionary. This used to be what kept it
        // from turning into a badfun when the session module reloaded;
        // each input now has a session module of its own, so a stored
        // fun stays valid either way.
        const bool isLambda =
            rhs != std::string::npos &&
            (source[rhs] == '&' ||
             (source[rhs] == '{' && source.find_first_not_of(" \t", rhs + 1) != std::string::npos &&
              source[source.find_first_not_of(" \t", rhs + 1)] == '|'));
        // A destructuring let binds through its pattern, so every name it
        // introduced has to be replayed, not just a single variable —
        // otherwise `let Just(x) = ...` stored x but later inputs could
        // not see it.
        const std::vector<std::string>& replayNames = lineBoundNames;
        if (isLambda) {
            m_localBinds += "  " + source + "\n";
        } else {
            for (const auto& name : replayNames) {
                // The replayed value comes back from the process dictionary
                // untyped, so lowering could not see what `pa` holds and
                // dispatched `pa.get(k)` dynamically by name — where a slot
                // called `get` lost to every other `get` ("Undefined function:
                // get for Server") while the checker, which replays the
                // original source, had accepted it. Carrying the type the
                // binding was checked at restores the static dispatch a file
                // gets. Only a type that checks as an annotation is carried;
                // anything else (type variables, Unknown) replays untyped.
                std::string annotation;
                if (patternLetNames.empty() && beamSemanticType &&
                    replTypeAnnotates(topDefsStr(), *beamSemanticType, prepareProbe)) {
                    annotation = " : " + *beamSemanticType;
                } else if (const auto typed = patternNameTypes.find(name);
                           typed != patternNameTypes.end() &&
                           replTypeAnnotates(topDefsStr(), typed->second, prepareProbe)) {
                    annotation = " : " + typed->second;
                }
                // A `var` replays as `var`: replaying it as `let` would make
                // every later line see an immutable binding and reject both
                // `name = v` and `name.foo!(v)`.
                m_localBinds += std::string("  ") + (isMutableLet ? "var " : "let ") + name +
                                annotation + " = BEAM.erlang.get(:kexrepl" + name + ")\n";
                if (isMutableLet && !isMutableBind(name)) {
                    m_mutableBinds.push_back(name);
                }
            }
        }
        m_beamSemanticBinds.erase(
            std::remove_if(
                m_beamSemanticBinds.begin(), m_beamSemanticBinds.end(),
                [&](const auto& binding) {
                    return std::find(replayNames.begin(), replayNames.end(), binding.first) !=
                           replayNames.end();
                }),
            m_beamSemanticBinds.end());
        m_beamSemanticBinds.emplace_back(replayNames.front(), source);
        if (pendingWith) {
            std::erase_if(m_sessionWiths, [&](const auto& with) {
                return with.capability == pendingWith->capability;
            });
            m_sessionWiths.push_back(*pendingWith);
            std::cout << "  (with " << pendingWith->capability << ")\n";
        }
    }
    return ReplStep::Next;
}

auto BeamReplSession::run() -> int {
    // ── Writable temp dir for per-eval user beams ─────────────────────
    char rtmpl[] = "/tmp/kex_irepl_XXXXXX";
    char* rtd = mkdtemp(rtmpl);
    if (!rtd) {
        std::cerr << "error: mkdtemp failed\n";
        return 1;
    }
    m_beamDir = rtd;

    // Runtime artifacts are produced explicitly by the toolchain build.
    m_rtPaDir = prebuiltRuntimeBeamDir();
    if (m_rtPaDir.empty()) {
        std::cerr << "error: prebuilt runtime artifacts are missing; "
                     "rebuild or reinstall the Kex toolchain\n";
        std::filesystem::remove_all(m_beamDir);
        return 1;
    }

    // Spawn ONE persistent erl VM for the whole session — driven by
    // runtime/src/kex_repl_driver.erl over stdin/stdout. This is what
    // makes spawned processes / registered names survive across REPL
    // inputs and turns session recompiles into hot-loads instead of
    // cold re-runs.
    {
        std::vector<std::string> erlArgs = {erlExecutable(), "-noshell", "-pa", m_beamDir};
        erlArgs.insert(erlArgs.end(), cliDistributionArgs.begin(), cliDistributionArgs.end());
        if (!m_rtPaDir.empty()) {
            erlArgs.push_back("-pa");
            erlArgs.push_back(m_rtPaDir);
        }
        // Loaded as a call first needs them, as in the program they were
        // built for.
        for (const auto& dir : m_beamDirs) {
            erlArgs.push_back("-pa");
            erlArgs.push_back(dir);
        }
        erlArgs.push_back("-eval");
        // allow_mocks/0 before the loop, in the same process the driver
        // evaluates input in — the BEAM half of "a REPL may mock" (issue #144).
        // The flag lives in the process dictionary, so this grants it for the
        // session and for nothing else.
        erlArgs.push_back(
            beamOtpFloorGuard() + environmentCookieCall() +
            "kex_test:allow_mocks(), kex_repl_driver:loop()");
        if (!m_vm.start(erlArgs)) {
            std::cerr << "error: could not start erl VM for BEAM REPL\n";
            std::filesystem::remove_all(m_beamDir);
            return 1;
        }
    }

    m_pendingHandshake = vmSend(m_vm, "info");
    // `-e` prints no banner, so its handshake is read at its first request,
    // and the VM boots while the line is checked and compiled.
    if (!replScriptOnly()) {
        if (!awaitVm()) {
            std::filesystem::remove_all(m_beamDir);
            return 1;
        }
        kex::printReplBanner(std::cout, "BEAM");
    }

    if (!loadBeamDirs()) {
        m_vm.close();
        std::filesystem::remove_all(m_beamDir);
        return 1;
    }

    // The history is the walker REPL's file too, so a session in one is
    // recalled in the other.
    const std::string historyFile = startReplInput(m_completionBase, !m_skipPrelude);

    // Where a module's `using`s are found: the session's source roots
    // (`--source-root`, then lib/ and src/ under the working directory), as a
    // build of a file there would search them. A `/load`-ed module used to
    // bring in only its own declarations, so `Store`'s `using Wire` left
    // `Statement` unknown, and every later input failed with that error.
    // A dependency that cannot be loaded is a refused `/load` or a failed
    // input here, not the end of the session.
    g_dependencyFailureThrows = true;
    m_replRoots = moduleRootsFor((std::filesystem::current_path() / "repl.kex").string());
    m_replProjectRoots = kex::withoutStandardLibraryRoots(m_replRoots);

    g_replCompletionContext = [&]() {
        ReplCompletionContext context;
        context.definitions = topDefsStr();
        context.interfaces = sessionInterfaces();
        context.check = [this](const std::string& path, const std::string& source) {
            return checkForCompletionIn(
                {sessionInterfaces(), [this](const std::string& name) { return hasUnitOf(name); },
                 m_sessionProviders},
                path, source);
        };
        for (const auto& [name, binding] : m_beamSemanticBinds) {
            context.bindings += "  " + binding + "\n";
        }
        return context;
    };

    while (true) {
        auto [read, ok] = readLine("kex(beam)> ");
        if (!ok) {
            break;
        }
        std::string input = replTrimLeadingIndent(std::move(read));
        if (input.empty() || replInputIsBlank(input)) {
            continue;
        }
        if (refuseReplCommandInScript(input)) {
            break;
        }
        if (kex::isReplExit(input)) {
            break;
        }
        const auto command = kex::parseReplCommand(input);
        using Command = kex::ReplCommandKind;
        if (command.kind == Command::Type ||
            (command.kind == Command::Help && !command.argument.empty())) {
            std::vector<std::pair<std::string, std::string>> definitions{{"<repl>", topDefsStr()}};
            for (const auto& file : m_loadedBeamFiles) {
                definitions.emplace_back(file, readFile(file));
            }
            runReplInfoCommand(
                command.kind, command.argument,
                [this](const std::string& code) {
                    std::string binds;
                    for (const auto& [name, binding] : m_beamSemanticBinds) {
                        binds += "  " + binding + "\n";
                    }
                    return checkReplProbe(
                        code,
                        topDefsStr() + "main do\n" + binds + replWithOpen(m_sessionWiths, "") +
                            "  " + code + "\n" + replWithClose(m_sessionWiths, "") + "end\n",
                        [this](kex::ast::Program& program) {
                            expandReplProgram(program);
                            mergeLoadedForCheck(program);
                            return ReplCheckContext{sessionInterfaces(), m_sessionProviders};
                        });
                },
                definitions);
            continue;
        }
        if (command.kind == Command::Help) {
            kex::printReplHelp(std::cout);
            continue;
        }
        if (command.kind == Command::Clear) {
            std::cout << kex::replClearScreenSequence() << std::flush;
            continue;
        }
        if (command.kind == Command::Reset) {
            m_topDefs.clear();
            m_signatures.clear();
            m_localBinds.clear();
            m_mutableBinds.clear();
            m_beamSemanticBinds.clear();
            m_sessionWiths.clear();
            std::cout << "  (bindings cleared)\n";
            continue;
        }
        std::optional<ReplSessionWith> pendingWith;
        if (command.kind == Command::With || command.kind == Command::Without) {
            try {
                input = handleReplWithCommand(input, m_sessionWiths, pendingWith);
            } catch (const std::exception& e) {
                std::cerr << "  " << replErrorText(e) << "\n";
                if (g_replLineFromScript) {
                    g_replScriptFailed = true;
                    break;
                }
                continue;
            }
            if (input.empty()) {
                continue;
            }
        }
        if (command.kind == Command::Set || command.kind == Command::Unset) {
            std::cerr << "  not yet available in the BEAM REPL\n";
            continue;
        }
        if (command.kind == Command::Complete) {
            printReplCompletions(command.argument);
            continue;
        }
        if (command.kind == Command::Load) {
            if (load(command.argument) == ReplStep::Stop) {
                break;
            }
            continue;
        }
        if (command.kind == Command::Unload) {
            std::string modName = command.argument;

            std::string entryAtom;
            if (m_kexiRegistry.isLoaded(modName)) {
                entryAtom = modName;
            } else {
                entryAtom = m_kexiRegistry.findEntryByShortName(modName);
            }

            if (entryAtom.empty()) {
                std::cerr << "  /unload: module '" << modName << "' is not loaded\n";
                continue;
            }

            auto* unit = m_kexiRegistry.getUnit(entryAtom);
            if (unit) {
                for (const auto& mod : unit->modules) {
                    request(
                        "exec",
                        "code:purge('" + mod.beamAtom + "'), code:delete('" + mod.beamAtom + "')");
                }
            }

            m_completionBase.loaded.erase("<kexi:" + entryAtom + ">");
            m_kexiRegistry.unloadUnit(entryAtom);
            std::cout << "  unloaded " << modName << "\n";
            continue;
        }
        if (command.kind == Command::Reload) {
            // Loaded files are re-read on every session build — no explicit
            // reload needed. /reset clears m_topDefs + m_localBinds but keeps
            // loaded paths; use /reset then /load each file again to refresh.
            std::cout << "  (loaded files are re-evaluated on each input)\n";
            continue;
        }

        // Accumulate do/end blocks, then chain consecutive clauses of the
        // same function so `let f(0) = ...` / `let f(n) = ...` combine,
        // and a bare `let f(` header keeps reading instead of being
        // accepted as a broken standalone clause. Matches the tree-walker.
        std::string source = input;
        int dc = replBlockDepth(source);
        bool cancelled = false;
        // A line that carries the input on (`  .map { ... }`) is read with
        // it, as a file reads it, once the input is complete so far.
        while (dc > 0 || replHasOpenDelimiter(source) ||
               (peekReplLine() && replContinuesInput(*peekReplLine()))) {
            g_replPendingInput = source;
            auto [cont, contOk] = readLine("  ...> ");
            if (takeReplInputCancelled()) {
                cancelled = true;
                break;
            }
            if (!contOk) {
                break;
            }
            source += "\n" + cont;
            dc = replBlockDepth(source);
        }
        g_replPendingInput.clear();
        if (cancelled) {
            std::cout << kex::color::apply(kex::color::gray) << "   (cancelled)"
                      << kex::color::apply(kex::color::reset) << "\n";
            continue;
        }
        // Clauses of one function are NOT gathered by reading ahead here. That
        // is what made a complete line hang on `...>`: after `let fact(0) = 1`
        // the REPL blocked waiting to see whether the next line was another
        // clause, with nothing on screen to say so. Each line is now accepted
        // on its own and clauses accumulate at definition time instead.

        // A `/with` value is one expression; a paste runs statement by
        // statement, as the file it came from would.
        const auto statements =
            pendingWith ? std::vector<std::string>{source} : replSplitStatements(source);
        bool stop = false;
        for (auto statement : statements) {
            if (auto body = replUnwrapMain(statement)) {
                statement = std::move(*body);
            }
            // The input is spliced into generated source, `IO.inspect(<input>)`
            // among it: a comment closing the input would take the rest of its
            // line with it, and a `;` would end the statement inside the call.
            statement = replStatementAlone(statement);
            try {
                if (evaluate(statement, classifyReplInput(statement), pendingWith) ==
                    ReplStep::Stop) {
                    stop = true;
                    break;
                }
            } catch (const std::exception& e) {
                std::cerr << "  " << replErrorText(e) << "\n";
                if (g_replLineFromScript) {
                    g_replScriptFailed = true;
                    stop = true;
                }
                // What follows a rejected statement would run without it.
                break;
            }
        }
        if (stop) {
            break;
        }
    }

    saveReplHistory(historyFile);

    m_vm.close();
    std::filesystem::remove_all(m_beamDir);
    return g_replScriptFailed ? 1 : 0;
}

// The tree-walking REPL (`kex` with no file, or a non-BEAM mode). One
// session: the evaluator every input runs in, and what has been defined.
class WalkerReplSession {
public:
    WalkerReplSession(bool skipPrelude, bool inspect)
        : m_skipPrelude(skipPrelude), m_inspect(inspect) {}
    auto run() -> int;

private:
    bool m_skipPrelude;
    // Whether an input's value is echoed as `=> value` (off: `--no-inspect`).
    bool m_inspect;
    // A line of `--init` or `--using` is not echoed: nobody typed it.
    auto inspects() const -> bool {
        return m_inspect && !g_replLineFromScript;
    }
    // Completion's index (prelude loaded once, updated on each input) and the
    // one inputs are checked in.
    ReplCompletionBase m_completionBase;
    // Made in `run`, after the banner: making one loads the prelude.
    std::optional<kex::interpreter::Evaluator> m_evaluator;
    // The top-level definitions entered so far, which a later input is checked
    // and completed against. One of the same key replaces an earlier one, and
    // `programs` are what ran for it, whose functions the evaluator then forgets.
    struct Definition {
        std::string key;
        std::string source;
        std::vector<const kex::ast::Program*> programs;
    };
    std::vector<Definition> m_definitions;
    ReplSignatures m_signatures;
    // Definitions no later one replaces (a `make`, a paste of several).
    int m_keptApart = 0;
    // Local bindings are evaluated one input at a time, but their source is
    // retained here so semantic analysis can infer the type of later inputs.
    std::vector<std::pair<std::string, std::string>> m_replBindings;
    std::vector<ReplSessionWith> m_sessionWiths;
    // Keep parsed programs alive so function closures can reference AST nodes
    std::vector<kex::ast::Program*> m_replPrograms;
    // The file each definition is read as, `<repl:name>` as in the BEAM REPL;
    // its tokens and nodes keep a view of the name, so it outlives them.
    std::deque<std::string> m_definitionFiles;
    // Every input's checked program, kept for the session: a later input
    // calls an earlier one's definitions, and the evaluator reads them all.
    std::vector<kex::hir::CheckedInput> m_checkedInputs;

    auto definitionsSource(const Definition* without = nullptr) const -> std::string {
        std::string source;
        for (const auto& definition : m_definitions) {
            if (&definition != without) {
                source += definition.source + "\n";
            }
        }
        return source;
    }
    // The key a definition is kept under, by its kind and name: `record Pt`
    // and `module Pt` are two.
    auto definitionKey(const std::string& source, const kex::ast::Program& program) -> std::string {
        std::set<std::string> functions;
        std::size_t others = 0;
        for (const auto& item : program.items) {
            if (const auto* function = std::get_if<std::unique_ptr<kex::ast::FunctionDef>>(&item)) {
                functions.insert((*function)->name);
            } else if (
                const auto* signature =
                    std::get_if<std::unique_ptr<kex::ast::TypeAnnotation>>(&item)) {
                functions.insert((*signature)->name);
            } else {
                ++others;
            }
        }
        if (functions.size() + others != 1 || source.rfind("make ", 0) == 0) {
            return "apart " + std::to_string(++m_keptApart);
        }
        const auto name = replDefinitionName(source);
        return (others == 0 ? "function" : source.substr(0, source.find(' '))) + " " + name;
    }
    auto define(std::string source, bool implicitDo) -> void;
    // The program an input is checked in: the session's definitions, then a
    // `main` replaying `bindingSource` (the earlier bindings).
    // `without` leaves out the definition the input replaces.
    auto sessionProgram(const std::string& bindingSource, const Definition* without = nullptr)
        -> std::unique_ptr<kex::ast::Program> {
        kex::Lexer lexer(
            definitionsSource(without) + "main do\n" + bindingSource + "end\n", "<repl>");
        kex::Parser parser(lexer.tokenizeAll(), "<repl>");
        auto session = std::make_unique<kex::ast::Program>(parser.parseProgram());
        expandReplProgram(*session);
        return session;
    }
    // What the session reads from disk, merged in before the check.
    auto prepareSession(kex::ast::Program& semantic) -> void {
        prependDeclarationsOf(semantic, m_replLoadedDepFiles);
        // A module the session names (`using Clocks`, `Clocks.stamp()`) is
        // checked from its source, as the BEAM REPL does. Without it the checker
        // knew the module's functions only from what the runtime had loaded, and
        // none of its capabilities: `with Clocks.Ticker = ...` was rejected as
        // "not a capability".
        resolveBeamDeps(
            semantic, m_walkerProjectRoots, &preludeSemanticInterfaces(),
            sourceModulesNamedBy(semantic));
    }
    // Keeps `checked` for the session and has the evaluator read it.
    auto keepChecked(kex::hir::CheckedInput checked) -> void {
        if (!checked.program) {
            return;
        }
        m_evaluator->addProgram(checked.program.get());
        m_checkedInputs.push_back(std::move(checked));
    }
    std::vector<LoadedDep> m_replLoadedDeps;
    // Their files, which the input check parses in as declarations: a file
    // with a `module Wire` header cannot be glued onto the session source.
    std::vector<std::string> m_replLoadedDepFiles;
    // Where a `/load`-ed file's `using`s are found: the project's roots.
    std::vector<std::string> m_walkerProjectRoots;
    // `/set` and `/unset` options.
    bool m_showTypes = true;
    bool m_showAst = false;
    bool m_showTokens = false;

    auto handleSet(const std::string& arg, bool enable) -> void {
        if (arg == "types") {
            m_showTypes = enable;
            std::cout << "  types: " << (enable ? "on" : "off") << "\n";
        } else if (arg == "ast") {
            m_showAst = enable;
            std::cout << "  ast: " << (enable ? "on" : "off") << "\n";
        } else if (arg == "tokens") {
            m_showTokens = enable;
            std::cout << "  tokens: " << (enable ? "on" : "off") << "\n";
        } else {
            std::cerr << "  Unknown option: " << arg << "\n";
            std::cerr << "  Available: types, ast, tokens\n";
        }
    }
    auto execProgram(kex::ast::Program* program, bool expanded = false)
        -> kex::interpreter::ValuePtr {
        if (!expanded) {
            expandReplProgram(*program);
        }
        if (m_showAst) {
            printAst(*program);
        }
        return m_evaluator->execute(*program);
    }
    auto showResult(
        const kex::interpreter::ValuePtr& result,
        const std::optional<std::string>& semanticType = std::nullopt) -> void {
        if (inspects() && result &&
            !std::holds_alternative<kex::interpreter::UnitValue>(result->data)) {
            std::cout << kex::color::apply(kex::color::gray) << "=> "
                      << kex::color::apply(kex::color::reset) << result->inspect();
            if (m_showTypes) {
                std::cout << " " << kex::color::apply(kex::color::gray) << ":"
                          << kex::color::apply(kex::color::reset) << " "
                          << kex::color::apply(kex::color::cyan)
                          << (semanticType ? *semanticType : result->typeName())
                          << kex::color::apply(kex::color::reset);
            }
            std::cout << "\n";
        }
    }
    // `/load file`: runs a `.kex` file's declarations into the session once it
    // checks with it.
    auto load(const std::string& filePath) -> ReplStep;
    // Evaluates one complete input; `implicitDo` when it is a `make X` whose
    // `do` the user left off, `pendingWith` a `/with` waiting for its value.
    auto
    evaluate(std::string source, bool implicitDo, const std::optional<ReplSessionWith>& pendingWith)
        -> void;
};

auto runWalkerRepl(bool skipPrelude, bool inspect) -> int {
    WalkerReplSession session(skipPrelude, inspect);
    return session.run();
}

auto WalkerReplSession::load(const std::string& filePath) -> ReplStep {
    if (!fileExists(filePath)) {
        std::cerr << "  /load: file not found: " << filePath << "\n";
        return ReplStep::Next;
    }
    try {
        auto src = readFile(filePath);
        kex::Lexer lex(std::move(src), filePath);
        kex::Parser parser(lex.tokenizeAll(), filePath);
        // Loaded definitions retain pointers into their parsed AST (function
        // bodies, make clauses, module members). Keep that Program alive for
        // the rest of the REPL session, just like definitions entered at the
        // prompt; a stack-local Program leaves those pointers dangling as
        // soon as /load returns.
        auto prog = std::make_unique<kex::ast::Program>(parser.parseProgram());
        kex::diagnostics::throwOnParseErrors(parser);
        auto deps = resolveBeamDeps(*prog, m_walkerProjectRoots, &preludeSemanticInterfaces());
        // Checked with the session before anything runs, as the definitions
        // that run (hir::checkReplInput): a file that does not check is refused,
        // rather than kept in the session source that every later input is
        // checked against, each failing with its error.
        expandReplProgram(*prog);
        {
            std::string bindingSource;
            for (const auto& [_, binding] : m_replBindings) {
                bindingSource += binding + "\n";
            }
            auto checked = kex::hir::checkReplInput(
                sessionProgram(bindingSource), *prog, {},
                [this](kex::ast::Program& semantic) { prepareSession(semantic); },
                &preludeSemanticInterfaces());
            if (!checked.program) {
                std::cerr << "  /load: " << filePath << " was not loaded: "
                          << (checked.error
                                  ? kex::diagnostics::formatBriefDiagnostic(*checked.error)
                                  : kex::diagnostics::formatBriefError("semantic analysis failed"))
                          << "\n";
                return ReplStep::Next;
            }
            keepChecked(std::move(checked));
        }
        m_replPrograms.push_back(prog.release());
        m_evaluator->execute(*m_replPrograms.back());
        for (auto& dep : deps) {
            if (dep.path &&
                std::find(m_replLoadedDepFiles.begin(), m_replLoadedDepFiles.end(), *dep.path) ==
                    m_replLoadedDepFiles.end()) {
                m_replLoadedDepFiles.push_back(*dep.path);
            }
            m_replLoadedDeps.push_back(std::move(dep));
        }
        m_definitions.push_back({"loaded " + filePath, readFile(filePath), {}});
        std::cout << "  loaded " << filePath << "\n";
    } catch (const std::exception& e) {
        std::cerr << "  /load: " << filePath << " was not loaded: " << replLoadFailure(e) << "\n";
    }
    return ReplStep::Next;
}

// A definition: checked against the session's, run, then kept, replacing an
// earlier one of that name.
auto WalkerReplSession::define(std::string source, bool implicitDo) -> void {
    // If the user wrote `make TypeName` without `do`, insert it
    // before parsing so the grammar's `expect(Do)` is satisfied.
    if (implicitDo) {
        auto nl = source.find('\n');
        if (nl != std::string::npos) {
            source.insert(nl, " do");
        } else {
            source += " do";
        }
    }
    const auto name = replDefinitionName(source);
    source = replWithSignature(m_signatures, source);
    const auto& file = m_definitionFiles.emplace_back("<repl:" + name + ">");
    const auto parse = [&](const std::string& text) {
        kex::Lexer lexer(text, file);
        kex::Parser parser(lexer.tokenizeAll(), file);
        // Kept for the session: what it defines points into it.
        auto* program = new kex::ast::Program(parser.parseProgram());
        m_replPrograms.push_back(program);
        kex::diagnostics::throwOnParseErrors(parser);
        return program;
    };
    auto* program = parse(source);
    const auto key = definitionKey(source, *program);
    const auto earlier =
        std::find_if(m_definitions.begin(), m_definitions.end(), [&](const Definition& definition) {
            return definition.key == key;
        });
    // The stored clauses with this one. Added after them it runs alone; put in
    // the place of one, the function is defined anew from all of them.
    std::string stored = source;
    bool replaces = false;
    if (earlier != m_definitions.end()) {
        auto clauses = replAddClause(earlier->source, source);
        stored = std::move(clauses.source);
        // One signature types every clause under it, so they are one function.
        replaces = clauses.replaced || replStartsWithSignature(earlier->source);
        if (replaces && stored != source) {
            program = parse(stored);
        }
    }
    expandReplProgram(*program);
    // Checked as the definitions that run, so a later call into them reads the
    // checker's decisions, and refused when the check does, as a file's are.
    std::optional<kex::hir::CheckedInput> checked;
    try {
        std::string bindingSource;
        for (const auto& [_, binding] : m_replBindings) {
            bindingSource += binding + "\n";
        }
        checked = kex::hir::checkReplInput(
            sessionProgram(bindingSource, replaces ? &*earlier : nullptr), *program, {},
            [this](kex::ast::Program& semantic) { prepareSession(semantic); },
            &preludeSemanticInterfaces());
    } catch (...) {
        // A session history that does not re-parse: run on the values.
    }
    if (checked && checked->analysis) {
        for (const auto& diagnostic : checked->analysis->diagnostics()) {
            // `let fact(0) = 1` waits for its other clauses, entered next.
            if (diagnostic.level == kex::semantic::Diagnostic::Level::Error &&
                diagnostic.code != kex::diag::Code::UncoveredClauses) {
                throw kex::semantic::DiagnosticError(diagnostic);
            }
        }
        keepChecked(std::move(*checked));
    }
    // Two `make`s giving a type one function conflict only within a file, which
    // is how later inputs read the session.
    if (source.rfind("make ", 0) == 0) {
        kex::Lexer lexer(definitionsSource() + source + "\n", "<repl>");
        kex::Parser parser(lexer.tokenizeAll(), "<repl>");
        auto session = parser.parseProgram();
        expandReplProgram(session);
        prepareSession(session);
        kex::semantic::Analyzer analyzer(&preludeSemanticInterfaces());
        analyzer.analyze(session);
        for (const auto& diagnostic : analyzer.diagnostics()) {
            if (diagnostic.code == kex::diag::Code::AmbiguousReceiverDefinition) {
                throw kex::semantic::DiagnosticError(diagnostic);
            }
        }
    }
    if (replaces) {
        for (const auto* defined : earlier->programs) {
            m_evaluator->forgetFunctions(*defined);
        }
        earlier->programs.clear();
    }
    execProgram(program, true);
    if (earlier == m_definitions.end()) {
        m_definitions.push_back({key, stored, {program}});
    } else {
        earlier->source = stored;
        earlier->programs.push_back(program);
    }
    const bool isImport = source.rfind("using ", 0) == 0;
    if (inspects()) {
        std::cout << kex::color::apply(kex::color::gray) << "=> "
                  << kex::color::apply(kex::color::reset) << (isImport ? "using " : "defined ")
                  << name << "\n";
    }
}

auto WalkerReplSession::evaluate(
    std::string source, bool implicitDo, const std::optional<ReplSessionWith>& pendingWith)
    -> void {
    if (const auto declared = replSignatureName(source)) {
        checkReplSignature(definitionsSource(), source, [this](kex::ast::Program& program) {
            expandReplProgram(program);
            prepareSession(program);
            return ReplCheckContext{&preludeSemanticInterfaces(), std::nullopt};
        });
        m_signatures[*declared] = source;
        if (inspects()) {
            showReplDeclared(*declared);
        }
        return;
    }
    if (classifyReplInput(source).definition) {
        define(source, implicitDo);
        m_signatures.erase(replDefinitionName(source));
    } else {
        // Wrap in main for expression evaluation
        const auto withExcept = pendingWith ? pendingWith->capability : std::string();
        const auto withOpen = replWithOpen(m_sessionWiths, withExcept);
        const auto withClose = replWithClose(m_sessionWiths, withExcept);
        const auto header = "main do\n" + withOpen;
        auto wrapped = header + source + "\n" + withClose + "end\n";
        kex::Lexer lexer(wrapped, "<repl>");
        auto tokens = lexer.tokenizeAll();
        // A runtime error names a line of the input as typed, not of the
        // `main` it runs in: the input's first line is line 1.
        const auto headerLines = static_cast<int>(std::count(header.begin(), header.end(), '\n'));
        for (auto& token : tokens) {
            if (token.location.line > headerLines) {
                token.location.line -= headerLines;
            }
        }
        kex::Parser parser(std::move(tokens), "<repl>");
        auto* program = new kex::ast::Program(parser.parseProgram());
        kex::diagnostics::throwOnParseErrors(parser);
        m_replPrograms.push_back(program);

        // A REPL `let` may intentionally shadow a previous binding. Keep
        // its name so the semantic replay can replace, rather than
        // redeclare, the old source.
        std::optional<std::string> bindingName;
        std::vector<std::string> boundNames;
        for (const auto& item : program->items) {
            const auto* main = std::get_if<std::unique_ptr<kex::ast::MainBlock>>(&item);
            if (!main || !*main || (*main)->body.empty()) {
                continue;
            }
            const auto& lastKind = replLastStatement(**main)->kind;
            // `var x = v` binds just as much as `let` does. The runtime value
            // lives in the m_evaluator's persistent REPL env either way; what
            // this record drives is the semantic replay below, and without it
            // the NEXT line's analysis reports `x` undefined.
            if (const auto* mutableBinding = std::get_if<kex::ast::VarExpr>(&lastKind)) {
                if (mutableBinding->pattern) {
                    std::vector<std::string> names;
                    collectPatternNames(*mutableBinding->pattern, names);
                    if (!names.empty()) {
                        bindingName = names.front();
                        boundNames = std::move(names);
                    }
                }
                continue;
            }
            const auto* binding = std::get_if<kex::ast::LetExpr>(&lastKind);
            if (!binding || !binding->pattern) {
                continue;
            }
            std::vector<std::string> names;
            collectPatternNames(*binding->pattern, names);
            if (!names.empty()) {
                bindingName = names.front();
                boundNames = std::move(names);
            }
        }

        // Runtime values intentionally erase phantom typestate parameters.
        // Analyze a parallel source containing prior REPL bindings so the
        // displayed type is the source-level type rather than FileHandle.
        std::optional<std::string> semanticType;
        std::optional<kex::semantic::Diagnostic> semanticError;
        // Before the try: its catch-all swallows exceptions so a stale
        // semantic history cannot break evaluation — this error must
        // surface instead.
        throwIfPartialPatternRebind(boundNames, m_replBindings);
        // The input is checked as the very statements that run: they are lent
        // to the checked program (the session's definitions and bindings) and
        // returned, so the checked program the evaluator reads (`hir`) answers
        // for the nodes it evaluates, as for a file.
        expandReplProgram(*program);
        kex::ast::MainBlock* inputMain = nullptr;
        for (auto& item : program->items) {
            if (auto* main = std::get_if<std::unique_ptr<kex::ast::MainBlock>>(&item);
                main && *main) {
                inputMain = main->get();
            }
        }
        // Its last statement (inside any `with` wrappers), found before the
        // statements are lent: the node, not its slot, is what is typed.
        const kex::ast::Expr* inputLast =
            inputMain && !inputMain->body.empty() ? replLastStatement(*inputMain) : nullptr;
        // The input checked as the statements that run (hir::checkReplInput).
        std::optional<kex::hir::CheckedInput> checked;
        try {
            std::string bindingSource;
            for (const auto& [name, binding] : m_replBindings) {
                if (!bindingName ||
                    std::find(boundNames.begin(), boundNames.end(), name) == boundNames.end()) {
                    bindingSource += binding + "\n";
                }
            }
            auto session = sessionProgram(bindingSource);
            // A `/with` value is checked against its capability after the input;
            // its type is not shown.
            std::vector<kex::ast::ExprPtr> after;
            if (pendingWith) {
                kex::Lexer withLexer(
                    "main do\nwith " + pendingWith->capability + " = " + pendingWith->binding +
                        " do\n0\nend\nend\n",
                    "<repl>");
                kex::Parser withParser(withLexer.tokenizeAll(), "<repl>");
                auto withProgram = withParser.parseProgram();
                for (auto& item : withProgram.items) {
                    if (auto* main = std::get_if<std::unique_ptr<kex::ast::MainBlock>>(&item);
                        main && *main) {
                        for (auto& statement : (*main)->body) {
                            after.push_back(std::move(statement));
                        }
                    }
                }
            }
            checked = kex::hir::checkReplInput(
                std::move(session), *program, std::move(after),
                [this](kex::ast::Program& semantic) { prepareSession(semantic); },
                &preludeSemanticInterfaces());
            semanticError = checked->error;
            // The input's last statement, lent with the rest: the same node.
            if (const auto* last = inputLast; last && checked->program) {
                semanticType = echoedTypeOf(*checked->analysis, *last);
            }
        } catch (...) {
            // Evaluation still works if an incomplete semantic history (for
            // example a loaded file with a main block) cannot be re-parsed.
        }

        if (semanticError) {
            throw kex::semantic::DiagnosticError(*semanticError);
        }

        if (checked) {
            keepChecked(std::move(*checked));
        }
        auto result = execProgram(program, true);
        if (pendingWith) {
            std::erase_if(m_sessionWiths, [&](const auto& with) {
                return with.capability == pendingWith->capability;
            });
            m_sessionWiths.push_back(*pendingWith);
            std::cout << "  (with " << pendingWith->capability << ")\n";
        } else {
            showResult(result, semanticType);
        }
        if (bindingName) {
            m_replBindings.erase(
                std::remove_if(
                    m_replBindings.begin(), m_replBindings.end(),
                    [&](const auto& binding) {
                        return std::find(boundNames.begin(), boundNames.end(), binding.first) !=
                               boundNames.end();
                    }),
                m_replBindings.end());
            m_replBindings.emplace_back(*bindingName, source);
        }
    }
}

auto WalkerReplSession::run() -> int {
    if (!replScriptOnly()) {
        kex::printReplBanner(std::cout, "");
    }

    const std::string historyFile = startReplInput(m_completionBase, !m_skipPrelude);

    m_evaluator.emplace(&preludeSemanticInterfaces());
    m_evaluator->setReplMode(true);
    // A REPL session is the user experimenting with their own machine, and
    // there is no other code present for a mock to deceive — the reason
    // Mock.* is gated elsewhere (issue #144) does not exist here.
    m_evaluator->setMocksAllowed(true);
    // Without this the m_evaluator keeps its default relative {"lib", "src"}
    // roots, so `using Regex` (or any opt-in stdlib module) failed with
    // "Unknown module" in the interpreter REPL while working both in scripts
    // and in the BEAM REPL. There is no file being run, so resolution is
    // anchored at the working directory plus the standard library roots.
    m_evaluator->setModuleRoots(
        moduleRootsFor((std::filesystem::current_path() / "<repl>").string()));
    std::string line;
    g_replCompletionContext = [&]() {
        ReplCompletionContext context;
        context.definitions = definitionsSource();
        for (const auto& [name, binding] : m_replBindings) {
            context.bindings += binding + "\n";
        }
        return context;
    };

    // The project modules a `/load`-ed file uses, found as a build of a file
    // in the working directory would find them, and kept alive for the same
    // reason. Without them `Store`'s `using Wire` left `Statement` unknown.
    g_dependencyFailureThrows = true; // as in the BEAM REPL
    m_walkerProjectRoots = kex::withoutStandardLibraryRoots(
        moduleRootsFor((std::filesystem::current_path() / "repl.kex").string()));

    static const std::string setOptionsHelp =
        "  Options for /set / /unset:\n"
        "    types         Show type of each result\n"
        "    ast           Show AST for each input\n"
        "    tokens        Show token stream for each input\n";
    while (true) {
        auto [read, ok] = readLine("kex> ");
        if (!ok) {
            break;
        }
        std::string input = replTrimLeadingIndent(std::move(read));
        line = input;
        if (refuseReplCommandInScript(line)) {
            break;
        }
        if (kex::isReplExit(line)) {
            break;
        }
        const auto command = kex::parseReplCommand(line);
        using Command = kex::ReplCommandKind;
        if (line.empty() || replInputIsBlank(line)) {
            continue;
        }

        // REPL commands
        if (command.kind == Command::Type ||
            (command.kind == Command::Help && !command.argument.empty())) {
            runReplInfoCommand(
                command.kind, command.argument,
                [this](const std::string& code) {
                    std::string binds;
                    for (const auto& [_, binding] : m_replBindings) {
                        binds += binding + "\n";
                    }
                    return checkReplProbe(
                        code,
                        definitionsSource() + "main do\n" + binds +
                            replWithOpen(m_sessionWiths, "") + code + "\n" +
                            replWithClose(m_sessionWiths, "") + "end\n",
                        [this](kex::ast::Program& program) {
                            expandReplProgram(program);
                            prepareSession(program);
                            return ReplCheckContext{&preludeSemanticInterfaces(), std::nullopt};
                        });
                },
                {{"<repl>", definitionsSource()}});
            continue;
        }
        if (command.kind == Command::Help) {
            kex::printReplHelp(std::cout, setOptionsHelp);
            continue;
        }
        if (command.kind == Command::Clear) {
            std::cout << kex::replClearScreenSequence() << std::flush;
            continue;
        }
        if (command.kind == Command::Set && command.argument.empty()) {
            std::cout << "  types:  " << (m_showTypes ? "on" : "off") << "\n"
                      << "  ast:    " << (m_showAst ? "on" : "off") << "\n"
                      << "  tokens: " << (m_showTokens ? "on" : "off") << "\n";
            continue;
        }
        if (command.kind == Command::Set) {
            handleSet(command.argument, true);
            continue;
        }
        if (command.kind == Command::Unset) {
            handleSet(command.argument, false);
            continue;
        }
        if (command.kind == Command::Complete) {
            printReplCompletions(command.argument);
            continue;
        }
        std::optional<ReplSessionWith> pendingWith;
        if (command.kind == Command::With || command.kind == Command::Without) {
            try {
                line = handleReplWithCommand(line, m_sessionWiths, pendingWith);
            } catch (const std::exception& e) {
                std::cerr << "  " << replErrorText(e) << "\n";
                if (g_replLineFromScript) {
                    g_replScriptFailed = true;
                    break;
                }
                continue;
            }
            if (line.empty()) {
                continue;
            }
        }
        if (command.kind == Command::Load) {
            if (load(command.argument) == ReplStep::Stop) {
                break;
            }
            continue;
        }
        if (command.kind == Command::Reload) {
            std::cerr << "  /reload not yet implemented (use /reset then /load to rebuild)\n";
            continue;
        }

        // Multi-line: accumulate if there are unmatched do/end blocks
        std::string source = line;

        // Returns true if `s` starts with `make <TypeName>` but has no
        // `do` keyword on the same line (implicit-do block opener).
        auto isMakeWithoutDo = [](const std::string& s) -> bool {
            if (s.rfind("make ", 0) != 0) {
                return false;
            }
            // Check that the rest is a type name (no explicit `do`)
            auto doPos = s.find(" do");
            return doPos == std::string::npos;
        };

        // `make TypeName` (no explicit `do`) implicitly opens a block.
        bool implicitDo = isMakeWithoutDo(source);
        int doCount = implicitDo ? 1 : replBlockDepth(source);

        bool cancelled = false;
        while (doCount > 0 || replHasOpenDelimiter(source) ||
               (peekReplLine() && replContinuesInput(*peekReplLine()))) {
            g_replPendingInput = source;
            auto [contLine, contOk] = readLine("...> ");
            if (takeReplInputCancelled()) {
                cancelled = true;
                break;
            }
            if (!contOk) {
                break;
            }
            line = contLine;
            source += "\n" + line;
            doCount = implicitDo ? 1 + replBlockDepth(source) : replBlockDepth(source);
        }
        g_replPendingInput.clear();
        if (cancelled) {
            std::cout << kex::color::apply(kex::color::gray) << "   (cancelled)"
                      << kex::color::apply(kex::color::reset) << "\n";
            continue;
        }
        // Clauses are not gathered by reading ahead — see the BEAM REPL above.
        // A complete line is accepted as soon as it is entered, and clauses of
        // one function accumulate where the definition is stored.

        // Show tokens if enabled
        if (m_showTokens) {
            kex::Lexer debugLexer(source);
            auto debugTokens = debugLexer.tokenizeAll();
            std::cout << "  tokens: ";
            for (const auto& t : debugTokens) {
                if (t.type == kex::TokenType::Eof || t.type == kex::TokenType::Newline) {
                    continue;
                }
                std::cout << kex::tokenTypeName(t.type);
                if (!t.value.empty()) {
                    std::cout << "[" << t.value << "]";
                }
                std::cout << " ";
            }
            std::cout << "\n";
        }
        // As in the BEAM REPL: a paste runs statement by statement.
        const auto statements = pendingWith || implicitDo ? std::vector<std::string>{source}
                                                          : replSplitStatements(source);
        bool stop = false;
        for (auto statement : statements) {
            if (auto body = replUnwrapMain(statement)) {
                statement = std::move(*body);
            }
            try {
                evaluate(std::move(statement), implicitDo, pendingWith);
            } catch (const std::exception& e) {
                std::cerr << "  " << replErrorText(e) << "\n";
                if (g_replLineFromScript) {
                    g_replScriptFailed = true;
                    stop = true;
                }
                // What follows a rejected statement would run without it.
                break;
            }
        }
        if (stop) {
            break;
        }
    }
    saveReplHistory(historyFile);
    return g_replScriptFailed ? 1 : 0;
}
