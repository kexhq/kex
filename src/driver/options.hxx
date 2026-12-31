#pragma once

// What the command line asked for (main.cxx's parseCommandLine fills it), as
// the compile pipeline and the walker commands read it.

#include "../interpreter/evaluator.hxx"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace kex::backend {
class Backend;
}

// What the CLI was asked to do. One enumerator per mode, chosen by the
// flags below and defaulted after option parsing; `compileRun` refines
// `Compile` (emit files vs. compile-and-run on the BEAM).
enum class Mode {
    Unset,
    Lex,
    Parse,
    Check,
    Compile,
    Run,
    Repl,
    BeamRepl,
    EmitCore,
    // The whole program for a backend other than BEAM, Options::backend.
    EmitProgram,
    EmitAst,
    EmitSyntax,
    Expand,
    Complete,
    Lsp,
};

inline auto emitsOtherBackend(Mode mode) -> bool {
    return mode == Mode::EmitProgram;
}

// The command line, read once by parseCommandLine and handed to the mode
// that runs. `exitNow` is set when an option has already finished the run
// (`--help`, `--version`, `--build-prelude`, a bad flag) with that status.
struct Options {
    // Unset until a flag picks a mode; whatever is still unset after option
    // parsing gets the default, which is BEAM (Compile + compileRun). The
    // tree-walk interpreter is opt-in: -R for a script, -i for a REPL.
    Mode mode = Mode::Unset;
    // Of Mode::EmitProgram.
    const kex::backend::Backend* backend = nullptr;
    // `--platform`, as given: where the program is to run.
    std::string platform;
    // `-P native`: what the backend writes is compiled to an executable.
    bool buildsExecutable = false;
    bool skipCheck = false;
    bool dumpTypes = false;
    bool jsonOutput = false;
    bool summaryMode = false;
    // `--skill [topic]`: print the guide to writing Kex, or one part of it.
    bool skillMode = false;
    // `--features`: what the program reaches that the target backend lacks
    // (BEAM, or the walker with -R).
    bool featuresMode = false;
    // -R was given, in whichever order: `--features` then reports the walker.
    bool walkerRequested = false;
    // No backend flag was given (-r, -R, -i, -c and the like): `-e` then runs
    // on the walker when it supports everything the code reaches.
    bool backendDefaulted = false;
    // `--explain CODE`: print what a diagnostic code means.
    std::optional<std::string> explainCode;
    // `--dump-hir` / `--verify-hir`: list every call site with what the
    // checker decided about it / fail when any is undecided (src/hir/).
    bool dumpHir = false;
    bool verifyHir = false;
    // `--build-prelude DIR`: run after every option is read, so `--verify-hir`
    // applies to the prelude wherever it stands.
    std::optional<std::string> buildPreludeDir;
    // `--build-stdlib DIR`: the opt-in standard library, after the prelude
    // (driver::buildStdlib, kexhq/kex#800).
    std::optional<std::string> buildStdlibDir;
    // `--eval-etf`: answer one `Evaluator.run` call for a BEAM program, its
    // request read from standard input (kex::interpreter::runEvaluatorRequest),
    // then exit.
    bool evalRequest = false;
    // `--source-stdin`: read the source as one frame from standard input
    // (readStdinFrame) instead of from the file named on the command line,
    // which then only names it in messages. How a BEAM program hands source to
    // `--emit-ast` / `--emit-syntax` without a temporary file.
    bool sourceFromStdin = false;
    // `--print-passes`: list the compile pipeline and the IR passes, then exit.
    bool printPasses = false;
    // `--print-pipeline-passes`: the pipeline a build would run, as text.
    bool printPipelinePasses = false;
    std::string completePrefix;
    std::string outputDir = ".";
    std::string astFilename;
    // --ast-locations: --emit-ast wraps every expression in its location, as
    // Kex.AST.parseLocated gives it (kexhq/kex#1592).
    bool astLocations = false;
    bool outputDirExplicit = false;
    // `--eval` code, run in order and then the session ends.
    std::vector<std::string> evalCode;
    // `--using` modules, entered as `using M` before anything else.
    std::vector<std::string> usingModules;
    // `--init`: a file whose lines boot the REPL before its first prompt.
    std::string initFile;
    // `--beam-dir`: directories of compiled modules the BEAM REPL starts on.
    std::vector<std::string> beamDirs;
    // Any of the three was given: their lines are queued in g_replScript.
    bool replEval = false;
    bool compileRun = false;
    bool skipPrelude = false;
    // `--no-inspect`: the REPL prints no `=> value` echo for an input.
    bool noInspect = false;
    bool collapseReport = false;
    bool allowMocks = false;
    kex::interpreter::Evaluator::TestReportMode testReportMode =
        kex::interpreter::Evaluator::TestReportMode::Pretty;
    std::vector<std::string> testFilters;
    std::optional<int> exitNow;
};

// Expands an entry program's `compiled do` code as main sets it up; `true`
// asks for the collapse report.
using ExpandProgram = std::function<bool(kex::ast::Program&, bool)>;
