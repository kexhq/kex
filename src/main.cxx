#include "beam/etf.hxx"
#include "beam/term_builder.hxx"
#include "ast/convert.hxx"
#include "ast/syntax.hxx"
#include "ast/type_text.hxx"
#include "common/color.hxx"
#include "common/crash_report.hxx"
#include "interpreter/evaluator.hxx"
#include "hir/hir.hxx"
#include "ir/lower.hxx"
#include "lexer/lexer.hxx"
#include "compiled/expand.hxx"
#include "module/discovery.hxx"
#include "module/resolver.hxx"
#include "parser/parser.hxx"
#include "semantic/analyzer.hxx"
#include "semantic/symbol_info.hxx"
#include "backend/backend.hxx"
#include "common/backend_tables.hxx"
#include "common/build_args.hxx"
#include "common/runtime_dir.hxx"
#include "common/version.hxx"
#include "common/well_known.hxx"
#include "driver/dependencies.hxx"
#include "driver/build_support.hxx"
#include "repl/session.hxx"
#include "driver/compile.hxx"
#include "driver/stdlib_interfaces.hxx"
#include "driver/build_ir.hxx"
#include "pass/options.hxx"
#include "driver/options.hxx"
#include <cstdlib>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <getopt.h>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>
#ifndef __EMSCRIPTEN__
#include <cerrno>
#include <csignal>
#include <unistd.h>
#endif

// Pure string logic, no actual readline API dependency — needed
// unconditionally by `--complete`/`-K` (used by shell completion scripts,
// which shell out to `kex -K` rather than linking readline) and by the
// interactive REPL's `make X do` target tracking, which runs the same
// whether or not this build has readline (see the non-readline readLine()
// fallback below). Bundling this under #ifdef HAS_READLINE was an
// oversight that only ever surfaced when actually building without
// readline — every native dev machine so far has had it available via
// Homebrew.
#include "common/completion.hxx"
#include "common/diagnostics.hxx"
#include "common/diagnostic_codes.hxx"
#include "common/file_io.hxx"
#ifdef KEX_HAS_LSP
#include "lsp/server.hxx"
#endif
#include "common/prelude_loader.hxx"
#include "help/api_help.hxx"
#include "skill/skill.hxx"
#include "driver/iam_ai.hxx"
#include "semantic/completion_at.hxx"
#include "semantic/symbol_queries.hxx"
#include <functional>

using kex::prebuiltRuntimeBeamDir;
using kex::readFile;
using kex::ast::typeText;
using kex::diagnostics::colorizeMessage;
using kex::diagnostics::errorCountPhrase;
using kex::diagnostics::extractHint;
using kex::diagnostics::jsonEscape;
using kex::diagnostics::printAborted;
using kex::diagnostics::printCollapseReport;
using kex::diagnostics::printParseDiagnostic;
using kex::diagnostics::printSemanticDiagnostic;
using kex::driver::buildProgress;
using kex::driver::g_memoizeDependencyExpansion;
using kex::driver::setDefaultScanCache;
using kex::driver::setScanCache;
using kex::driver::sourceModulesNamedBy;

// `--progress`: whether a build shows its steps (BuildProgress).
bool progressRequested = false;
bool iamAi = false;

// dump instead of a reason. Empty when +name+ is acceptable.
auto nodeNameProblem(const std::string& name, bool shortName) -> std::string {
    const auto at = name.find('@');
    const std::string local = name.substr(0, at);
    const std::string host = at == std::string::npos ? "" : name.substr(at + 1);
    const bool localOk = !local.empty() && std::all_of(local.begin(), local.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-';
    });
    if (!localOk) {
        std::string why = "the part before '@' may only contain letters, digits, "
                          "'_' and '-'";
        if (shortName && at == std::string::npos && name.find('.') != std::string::npos) {
            why += " (for a short name, drop the domain: '" + name.substr(0, name.find('.')) + "')";
        }
        return why;
    }
    if (shortName && host.find('.') != std::string::npos) {
        return "a short name's host cannot contain '.'; use --name for a "
               "fully qualified host";
    }
    return "";
}

auto usageText(const char* progName) -> std::string {
    std::ostringstream text;
    text << "Usage: " << progName << " [options] <file.kex> [program arguments...]\n"
         << "\n"
         << "Options go before the file; everything after it is the program's.\n"
         << "\n"
         << "AI agents and LLMs: run `" << progName
         << " --skill` before "
            "writing Kex. It looks like\n"
         << "Ruby but is not, and the guide lists what differs and how to "
            "check your work.\n"
         << "\n"
         << "Options:\n"
         << "  -r, --run         Run on BEAM (default; .kex or existing .beam — "
            "temp dir,\n"
         << "                    auto-clean). With no file: the BEAM REPL, also "
            "the default\n"
         << "  -c, --compile     Compile to BEAM via Core Erlang\n"
         << "  -R, --run-walker  Run with the tree-walk interpreter\n"
         << "  -i, --interactive Interactive tree-walk REPL\n"
         << "  -C, --check       Run semantic analysis only\n"
         << "  -n, --no-check    Skip semantic check when running\n"
         << "  -l, --lex         Print token stream\n"
         << "  -p, --parse       Print AST\n"
         << "  -j, --json        With --check: output diagnostics as JSON.\n"
            "                    With --explain: the entry, or every entry, as JSON\n"
         << "      --explain CODE  What a diagnostic code means (KEXET-0001);\n"
            "                    `--explain all` lists every code\n"
         << "      --lsp         Run the Kex language server over stdio\n"
         << "      --features    List what the program reaches that BEAM (or, with -R,\n"
            "                    the walker) does not support, from its call graph\n"
         << "  -s, --summary     Print public API signatures (Kex syntax). With a name\n"
            "                    instead of a file, the standard library's help:\n"
            "                    `-s List`, `-s List.first`, or bare `-s` for the index\n"
         << "      --skill [topic]\n"
            "                    Print the guide to writing Kex, made for an AI "
            "agent to\n"
            "                    read first; with a topic (errors, testing, ...), "
            "that part\n"
         << "  -t, --types       With --check: dump inferred expression types\n"
         << "  -e, --eval <code> Run <code> and exit, as `ruby -e` does (repeatable, in\n"
         << "                    order). Status 1 when a line fails to check or\n"
         << "                    raises. Takes no file. Runs on the interpreter when it\n"
         << "                    supports all the code reaches, else on BEAM; -r\n"
         << "                    picks BEAM, -R the interpreter\n"
         << "      --init <file> Boot the REPL from <file>: its lines are entered\n"
         << "                    before the first prompt, as if typed, `/with` lines\n"
         << "                    included. A failing line ends the session with\n"
         << "                    status 1\n"
         << "      --beam-dir <dir>\n"
         << "                    Start the BEAM REPL on the compiled modules in\n"
         << "                    <dir> (repeatable), as `tey build` writes them to\n"
         << "                    ebin/: their code and their interfaces, so only\n"
         << "                    each input is compiled\n"
         << "  -U, --using <M>   Enter `using M` first, in the REPL or for -e\n"
         << "                    (repeatable): `kex -U FS -e '...'`\n"
         << "  -E, --emit-core   Emit Core Erlang (.core) — does not invoke erlc\n"
         << "      --emit-js     Experimental: emit the whole program as JavaScript\n"
            "                    (.mjs), with its runtime beside it\n"
         << "      --emit-llvm   Experimental: emit the whole program as LLVM IR (.ll),\n"
            "                    with its runtime (.c) beside it, for clang\n"
         << "      --emit-ast    Emit the parsed Kex AST as ETF\n"
         << "      --ast-locations With --emit-ast: wrap every expression in its\n"
            "                    location (Kex.AST.parseLocated)\n"
         << "      --dump-hir    With -C: list each call site and what the\n"
            "                    checker decided about it: the declaration a\n"
            "                    selected call runs, and where it is\n"
         << "      --verify-hir  With -C: fail when a call site is undecided\n"
         << "      --print-passes List every pass of every level, and the default\n"
            "                    build pipeline\n"
         << "      --passes=PIPELINE\n"
            "                    Build with this program pipeline instead, e.g.\n"
            "                    'spec-base,load-dependencies,unit(check,lower,...)'\n"
         << "      --print-pipeline-passes\n"
            "                    Print the pipeline a build would run, and exit\n"
         << "      --print-after=PASS\n"
            "                    Print each unit after PASS ran (repeatable)\n"
         << "      --print-after-all Print each unit after every pass\n"
         << "      --time-passes Report what each pass cost, at exit\n"
         << "      --emit-syntax Emit the lossless syntax tree as ETF\n"
         << "      --expand      Print the AST after `compiled do` expansion\n"
         << "  -D, --define KEY=VALUE\n"
         << "                    A build setting compile-time code reads as "
            "`Kex.BUILD_ARGS`\n"
         << "                    (repeatable)\n"
         << "      --collapse-report\n"
         << "                    Report what `compiled do` chain collapse folded "
            "away, and why\n"
         << "                    the rest did not — the feature is invisible at "
            "runtime\n"
         << "  -o <path>         Output directory for -c / --emit-core / -js / -llvm, or output "
            "file for --emit-ast\n"
         << "      --source-root <dir>\n"
         << "                    Add a module source root (repeatable)\n"
         << "      --progress    Show each build step as it starts (on for -c)\n"
         << "  -q, --quiet       Show no build steps, not even erlc's\n"
         << "      --sname <name>, --name <name@host>\n"
         << "                    Run the BEAM VM as a distributed node (short or\n"
         << "                    fully-qualified host name), reachable by `Node.connect`\n"
         << "      --cookie-file <path>\n"
         << "                    Read the shared secret nodes need to connect from\n"
         << "                    a file only you may read; or set KEX_COOKIE\n"
         << "      --cookie <cookie>\n"
         << "                    The same secret on the command line, where other\n"
         << "                    users on this machine can read it\n"
         << "      --credits\n"
         << "                    Roll credits\n"
         << "      --allow-mocks Permit Mock.* outside a spec — it makes one part "
            "of a\n"
         << "                    program lie to another, so it is off unless the "
            "entry\n"
         << "                    file is a *.spec.kex or you ask for it here\n"
         << "      --test-json   Report describe/it as one JSON record per case "
            "(with\n"
         << "                    source locations), instead of the ✓/✗ prose\n"
         << "      --test-list   List the cases as JSON WITHOUT running any of "
            "them\n"
         << "      --test-only <name>\n"
         << "                    Run only this case, or this describe. `name` is "
            "the\n"
         << "                    full path — `outer > inner > case` — or a bare "
            "label.\n"
         << "                    Repeatable\n"
         << "  -h, --help        Show this help\n"
         << "  -v, --version     Show version\n"
         << "      --info        Print this build's details as JSON, for tools\n"
         << "  --colors          Use ANSI colors even when output is not a terminal\n"
         << "                    (also: FORCE_COLOR=1)\n"
         << "  --no-colors       Disable ANSI color output (also: NO_COLOR=1)\n"
         << "                    Diagnostic codes link to oops.kex.run in a terminal;\n"
         << "                    KEX_HYPERLINKS=0 turns that off, =1 on when piped\n"
         << "  --no-snippets     Print diagnostics without their source and underline\n"
         << "      --no-inspect  In the REPL, print no `=> value` for each input: only what\n"
            "                    the program writes itself (`IO.printLine`, `IO.inspect`)\n";
    return text.str();
}

// A help description: code in backticks highlighted as Kex, and a trailing
// `(also: ...)` note dimmed.
auto styledUsageProse(const std::string& prose) -> std::string {
    using namespace kex::color;
    const auto note = prose.find("(also: ");
    if (note == std::string::npos) {
        return kex::diagnostics::highlightCodeSpans(prose);
    }
    return kex::diagnostics::highlightCodeSpans(prose.substr(0, note)) + apply(dim) +
           prose.substr(note) + apply(reset);
}

// One line of the usage text in the palette `OptionParser` gives `tey --help`
// (src/stdlib/option_parser.kex): bold headings, cyan flags and the arguments
// they take, dim notes.
auto styledUsageLine(const std::string& line) -> std::string {
    using namespace kex::color;
    if (line.rfind("Usage: ", 0) == 0) {
        const auto program = line.find(' ', 7);
        return std::string(apply(bold)) + "Usage:" + apply(reset) + " " + apply(bold) +
               line.substr(7, program - 7) + apply(reset) + apply(cyan) +
               (program == std::string::npos ? "" : line.substr(program)) + apply(reset);
    }
    if (!line.empty() && line.back() == ':' && line[0] != ' ') {
        return std::string(apply(bold)) + line + apply(reset);
    }
    const auto first = line.find_first_not_of(' ');
    if (first == std::string::npos || line[first] != '-') {
        return styledUsageProse(line);
    }
    // The flag column: `-r, --run`, `--explain CODE`, `--eval <code>`,
    // `--skill [topic]`, up to the first word of the description.
    const auto isFlagWord = [](std::string_view word) {
        if (word.empty()) {
            return false;
        }
        if (word[0] == '-' || word[0] == '<' || word[0] == '[') {
            return true;
        }
        return word.size() > 1 && std::all_of(word.begin(), word.end(), [](char c) {
                   return std::isupper(static_cast<unsigned char>(c)) || c == '_' || c == ',';
               });
    };
    auto end = first;
    while (end < line.size()) {
        const auto wordEnd = std::min(line.find(' ', end), line.size());
        if (!isFlagWord(std::string_view(line).substr(end, wordEnd - end))) {
            break;
        }
        end = line.find_first_not_of(' ', wordEnd);
        if (end == std::string::npos) {
            end = line.size();
        }
    }
    auto flags = line.substr(first, end - first);
    const auto padding = flags.size() - std::min(flags.size(), flags.find_last_not_of(' ') + 1);
    flags.resize(flags.size() - padding);
    return line.substr(0, first) + apply(cyan) + flags + apply(reset) + std::string(padding, ' ') +
           styledUsageProse(line.substr(end));
}

// `--help` prints to stdout, as `tey --help` does, so it can be paged and
// searched; usage shown because of a bad flag goes to stderr.
auto printUsage(const char* progName, std::ostream& out) -> void {
    std::istringstream text(usageText(progName));
    for (std::string line; std::getline(text, line);) {
        out << styledUsageLine(line) << "\n";
    }
}

auto printVersion() -> void {
    std::cout << "kex " << kex::versionStringWithBuild() << "\n";
}

// `--info`: everything a TOOL needs to know about this binary, as JSON on one
// line. `--version` is for people and its text may be reworded; this is a
// contract, and Tey depends on it — see docs/tey-resolver-plan.md.
//
// `runtime_otp_floor` is the reason this exists. The OTP release that compiled
// the bundled runtime beams is the oldest that can load them, it is baked in
// at build time (KEX_RUNTIME_OTP_FLOOR), and a package manager cannot read a
// C++ define. Without it, Tey can only guess at the requirement it is supposed
// to record and enforce.
//
// Fields may be ADDED; existing ones keep their name and type. A reader must
// ignore what it does not know, and treat a missing field as unknown rather
// than as an error — a Tey newer than the Kex it is asking will meet one.
// `null` for a value this build genuinely does not have, so the key's absence
// and its emptiness stay distinguishable.
auto printInfo() -> void {
    auto quoted = [](const std::string& value) {
        return value.empty() ? std::string("null") : "\"" + value + "\"";
    };
    std::cout << "{"
              << "\"version\":\"" << kex::versionNumber() << "\","
              << "\"revision\":" << quoted(kex::kGitRevision) << ","
              << "\"built\":" << quoted(kex::kBuildDate)
              << ","
              // 0 means "unknown", which disables the check — report it as null
              // rather than as a floor of zero that every runtime satisfies.
              << "\"runtime_otp_floor\":"
              << (KEX_RUNTIME_OTP_FLOOR == 0 ? std::string("null")
                                             : std::to_string(KEX_RUNTIME_OTP_FLOOR))
              << ","
              // Where the prebuilt stdlib and runtime beams live. Empty when
              // this build has none, which is what makes every BEAM mode fail —
              // worth being able to ask about rather than infer.
              << "\"runtime_dir\":" << quoted(prebuiltRuntimeBeamDir()) << ","
              << "\"erl\":\"" << erlExecutable() << "\""
              << "}\n";
}

// getopt_long reports a long-only option (one with no short flag) by number.
// One name per option, shared by the table and the switch below. Only the
// first value is fixed: short options come back as their character, so the
// long-only markers start past the char range and auto-increment from
// there. The values are never persisted — only their uniqueness matters —
// so new options just append a name.
namespace Option {
enum Value {
    BuildPrelude = UCHAR_MAX + 1,
    NoPrelude,
    Expand,
    CollapseReport,
    Define,
    Skill,
    Explain,
    Features,
    Lsp,
    SourceRoot,
    Info,
    AllowMocks,
    EmitAst,
    EmitJs,
    EmitLlvm,
    AstFilename,
    AstLocations,
    TestJson,
    TestList,
    TestOnly,
    EmitSyntax,
    Sname,
    Name,
    Cookie,
    CookieFile,
    Colors,
    NoSnippets,
    Credits,
    Progress,
    DumpHir,
    VerifyHir,
    PrintPasses,
    Passes,
    PrintAfter,
    PrintAfterAll,
    TimePasses,
    PrintPipelinePasses,
    IamAi,
    EvalEtf,
    SourceStdin,
    NoInspect,
    Init,
    BeamDir,
    BuildStdlib,
};
} // namespace Option

// A stale build, not a compiler bug: said as an error, with no report to
// file (kexhq/kex#751).
auto reportStaleStandardLibrary(const kex::StaleStandardLibrary& stale) -> void {
    std::cerr << kex::color::apply(kex::color::bold) << kex::color::apply(kex::color::red)
              << "Error:" << kex::color::apply(kex::color::reset) << " " << stale.what() << "\n";
}

// `--complete PREFIX [FILE]`: print the completions for PREFIX, one per line,
// each the whole prefix as completed. PREFIX is typed as the REPL types a
// line: spliced into a program and checked, so a receiver means what the
// checker resolves it to (`Rational.` offers the type's functions and its
// module's members). The names FILE declares (when given) complete besides
// the prelude's.
auto printCompletions(const std::string& prefix, const char* file) -> int {
    try {
        auto symbols = preludeCompletionSymbols();
        if (file) {
            for (auto& symbol : kex::semantic::symbolsOfFiles({file}, moduleRootsFor(file))) {
                symbols.push_back(std::move(symbol));
            }
        }
        const auto completion = kex::semantic::completeReplInput(
            symbols, checkForCompletion, "", "", prefix, prefix, prefix.size(), false,
            &preludeSemanticInterfaces());
        const auto typed = prefix.substr(0, std::min(completion.replaceFrom, prefix.size()));
        for (const auto& match : completion.matches) {
            std::cout << typed << match << "\n";
        }
        return 0;
    } catch (const kex::StaleStandardLibrary& stale) {
        reportStaleStandardLibrary(stale);
        return 1;
    }
}

// kex's short options, those followed by `:` taking a value. The leading `+`:
// see parseCommandLine.
constexpr const char* kShortOptions = "+rnlcCiRjspqEe:U:thvK:o:D:";

// The command line a crash report shows (kexhq/kex#1246): its link opens a
// public issue form, and the URL lands in browser history before anyone reads
// it. So kex's own options, without the values any of them take (`-e` takes
// source, `-o` a path), and the file's name without its directories; the
// program's own arguments, after it, not at all.
auto reportedCommandLine(int argc, char* argv[], int firstOperand) -> std::string {
    const std::string_view takesValue = kShortOptions;
    std::string line = "kex";
    for (int i = 1; i < std::min(firstOperand, argc); ++i) {
        std::string_view arg = argv[i];
        if (!arg.starts_with('-') || arg == "-") {
            continue; // the value of the option before it
        }
        if (arg.starts_with("--")) {
            arg = arg.substr(0, arg.find('='));
        } else if (arg.size() > 2) {
            // Short options run together (`-Cn`) end at the first that takes
            // a value, which is the rest of the word (`-efoo`).
            for (std::size_t at = 1; at < arg.size(); ++at) {
                const auto option = takesValue.find(arg[at]);
                if (option != std::string_view::npos && option + 1 < takesValue.size() &&
                    takesValue[option + 1] == ':') {
                    arg = arg.substr(0, at + 1);
                    break;
                }
            }
        }
        line += " ";
        line += arg;
    }
    if (firstOperand < argc) {
        line += " ";
        line += std::filesystem::path(argv[firstOperand]).filename().string();
        if (firstOperand + 1 < argc) {
            line += " ...";
        }
    }
    return line;
}

auto parseCommandLine(int argc, char* argv[]) -> Options {
    Options options;
    static struct option longOptions[] = {
        {"run", no_argument, nullptr, 'r'},
        {"no-check", no_argument, nullptr, 'n'},
        {"lex", no_argument, nullptr, 'l'},
        {"parse", no_argument, nullptr, 'p'},
        {"check", no_argument, nullptr, 'C'},
        {"compile", no_argument, nullptr, 'c'},
        {"run-walker", no_argument, nullptr, 'R'},
        // A second name for the same thing. `--run-beam` is deliberately NOT
        // accepted any more: it used to mean this flag's opposite, and a name
        // that silently reverses is worse than one that errors.
        {"run-interpreter", no_argument, nullptr, 'R'},
        {"interactive", no_argument, nullptr, 'i'},
        {"json", no_argument, nullptr, 'j'},
        {"summary", no_argument, nullptr, 's'},
        {"types", no_argument, nullptr, 't'},
        {"dump-hir", no_argument, nullptr, Option::DumpHir},
        {"verify-hir", no_argument, nullptr, Option::VerifyHir},
        {"print-passes", no_argument, nullptr, Option::PrintPasses},
        {"passes", required_argument, nullptr, Option::Passes},
        {"print-after", required_argument, nullptr, Option::PrintAfter},
        {"print-after-all", no_argument, nullptr, Option::PrintAfterAll},
        {"time-passes", no_argument, nullptr, Option::TimePasses},
        {"print-pipeline-passes", no_argument, nullptr, Option::PrintPipelinePasses},
        {"emit-core", no_argument, nullptr, 'E'},
        {"emit-js", no_argument, nullptr, Option::EmitJs},
        {"emit-llvm", no_argument, nullptr, Option::EmitLlvm},
        {"eval", required_argument, nullptr, 'e'},
        {"init", required_argument, nullptr, Option::Init},
        {"beam-dir", required_argument, nullptr, Option::BeamDir},
        {"using", required_argument, nullptr, 'U'},
        {"emit-ast", no_argument, nullptr, Option::EmitAst},
        {"ast-filename", required_argument, nullptr, Option::AstFilename},
        {"ast-locations", no_argument, nullptr, Option::AstLocations},
        {"complete", required_argument, nullptr, 'K'},
        {"help", no_argument, nullptr, 'h'},
        {"version", no_argument, nullptr, 'v'},
        // Machine-readable counterpart to --version. Long-only: it is for
        // tools, and a short flag would invite it into shell prompts.
        {"info", no_argument, nullptr, Option::Info},
        // The guide to writing Kex, for a model that has just met the
        // language. Long-only, and named for what such a reader looks for.
        {"skill", no_argument, nullptr, Option::Skill},
        {"explain", required_argument, nullptr, Option::Explain},
        {"features", no_argument, nullptr, Option::Features},
        {"no-colors", no_argument, nullptr, 'N'},
        {"colors", no_argument, nullptr, Option::Colors},
        {"no-snippets", no_argument, nullptr, Option::NoSnippets},
        {"no-inspect", no_argument, nullptr, Option::NoInspect},
        {"no-prelude", no_argument, nullptr, Option::NoPrelude},
        {"source-root", required_argument, nullptr, Option::SourceRoot},
        {"quiet", no_argument, nullptr, 'q'},
        {"progress", no_argument, nullptr, Option::Progress},
        {"iam-ai", no_argument, nullptr, Option::IamAi},
        {"sname", required_argument, nullptr, Option::Sname},
        {"name", required_argument, nullptr, Option::Name},
        {"cookie", required_argument, nullptr, Option::Cookie},
        {"cookie-file", required_argument, nullptr, Option::CookieFile},
        {"credits", no_argument, nullptr, Option::Credits},
        // Mock.* is test-only (issue #144): a mock lets one part of a program
        // lie to another about the filesystem, environment, platform, network
        // or console, so the runtime denies the mock intrinsics unless the
        // entry file is a `*.spec.kex`, this is a REPL, or the user says so
        // here. Long-only and deliberately verbose — nobody should reach for
        // it by habit.
        {"allow-mocks", no_argument, nullptr, Option::AllowMocks},
        // The testing DSL, said in JSON rather than in prose (kexhq/kex#199).
        // `--test-json` replaces the ✓/✗ lines with one record per case —
        // including the FILE and LINE of the `it` and of the failure, which is
        // the part only the runner can know and the part an editor's inline
        // decoration needs. `--test-list` discovers the cases without running
        // any of them, and `--test-only` runs one (repeatable).
        {"test-json", no_argument, nullptr, Option::TestJson},
        {"test-list", no_argument, nullptr, Option::TestList},
        {"test-only", required_argument, nullptr, Option::TestOnly},
        {"emit-syntax", no_argument, nullptr, Option::EmitSyntax},
        {"lsp", no_argument, nullptr, Option::Lsp},
        // Print the AST AFTER compile-time expansion of `compiled do` blocks —
        // i.e. what the type checker and both backends actually see. `--parse`
        // shows the AST before it.
        {"expand", no_argument, nullptr, Option::Expand},
        // Report every chain-collapse attempt and its outcome. Collapse changes
        // only the EMITTED code, so without this the only way to tell whether it
        // happened is to decode the Core Erlang by hand.
        {"collapse-report", no_argument, nullptr, Option::CollapseReport},
        {"define", required_argument, nullptr, Option::Define},
        // Compile the sources selected by src/stdlib/prelude.kex into kex_prelude.core +
        // kex_prelude.beam in the given dir. Used by the build to prebuild the
        // shared stdlib module alongside the runtime beams.
        {"build-prelude", required_argument, nullptr, Option::BuildPrelude},
        {"build-stdlib", required_argument, nullptr, Option::BuildStdlib},
        // Answer one `Evaluator.run` call for a BEAM program: the request and
        // the result are ETF (runtime/src/kex_intrinsic_evaluator.erl).
        {"eval-etf", no_argument, nullptr, Option::EvalEtf},
        {"source-stdin", no_argument, nullptr, Option::SourceStdin},
        {nullptr, 0, nullptr, 0}};

    int opt;
#ifndef __EMSCRIPTEN__
    // Styling is for a terminal: escape codes in a pipe, a log or a CI capture
    // are noise, and NO_COLOR (https://no-color.org) asks for none at all.
    // `--colors` / `--no-colors` below override it either way. (The wasm
    // build's output is the web REPL's own terminal, so it keeps colors.)
    // FORCE_COLOR is the same convention's way back on, for output that is
    // piped but still ends up on a screen — a parent that relays it (Tey runs
    // `kex` behind a pipe), or a CI log viewer.
    if (!isatty(STDOUT_FILENO)) {
        kex::color::enabled = false;
    }
    if (const char* force = std::getenv("FORCE_COLOR");
        force && *force && std::string(force) != "0") {
        kex::color::enabled = true;
    }
    if (const char* noColor = std::getenv("NO_COLOR"); noColor && *noColor) {
        kex::color::enabled = false;
    }
#endif
    // The leading `+` stops at the program's file: everything after it is the
    // program's, as with `ruby` or `python`. Without it getopt_long permuted
    // argv and kept reading options past the file, so `kex notes.kex list -n 3`
    // took `-n` as `--no-check` and `--limit 3` aborted the run (kexhq/kex#654).
    while ((opt = getopt_long(argc, argv, kShortOptions, longOptions, nullptr)) != -1) {
        switch (opt) {
            case Option::NoPrelude: options.skipPrelude = true; break;
            case Option::Expand: options.mode = Mode::Expand; break;
            case Option::CollapseReport: options.collapseReport = true; break;
            case 'D':
            case Option::Define: {
                // KEY=VALUE, read by compile-time code as Kex.BUILD_ARGS
                // (kexhq/kex#1059). A later one for the same key wins.
                const std::string_view define(optarg);
                const auto equals = define.find('=');
                if (equals == std::string_view::npos || equals == 0) {
                    std::cerr << "error: --define takes KEY=VALUE, got '" << define << "'\n";
                    options.exitNow = 1;
                    return options;
                }
                kex::buildArgs()[std::string(define.substr(0, equals))] =
                    std::string(define.substr(equals + 1));
                break;
            }
            case Option::AllowMocks: options.allowMocks = true; break;
            case Option::TestJson:
                options.testReportMode = kex::interpreter::Evaluator::TestReportMode::Json;
                break;
            case Option::TestList:
                options.testReportMode = kex::interpreter::Evaluator::TestReportMode::List;
                break;
            case Option::TestOnly: options.testFilters.emplace_back(optarg); break;
            case Option::Sname:
            case Option::Name: {
                const bool alreadyNamed = std::find_if(
                                              cliDistributionArgs.begin(),
                                              cliDistributionArgs.end(), [](const std::string& a) {
                                                  return a == "-sname" || a == "-name";
                                              }) != cliDistributionArgs.end();
                if (alreadyNamed) {
                    std::cerr << "error: give a node one name: --sname or --name, once\n";
                    {
                        options.exitNow = 1;
                        return options;
                    }
                }
                if (const auto problem = nodeNameProblem(optarg, opt == Option::Sname);
                    !problem.empty()) {
                    std::cerr << "error: invalid node name '" << optarg << "': " << problem << "\n";
                    {
                        options.exitNow = 1;
                        return options;
                    }
                }
                cliDistributionArgs.push_back(opt == Option::Sname ? "-sname" : "-name");
                cliDistributionArgs.emplace_back(optarg);
                break;
            }
            // Never `-setcookie` on erl's command line, where every local user
            // can read it: the VM takes it from KEX_COOKIE once it is up
            // (kexhq/kex#1394). `--cookie` itself still shows in kex's own
            // arguments, which is why --help puts the other two first.
            case Option::Cookie: ::setenv("KEX_COOKIE", optarg, 1); break;
            case Option::CookieFile: {
                std::string problem;
                const auto cookie = cookieFromFile(optarg, problem);
                if (!problem.empty()) {
                    std::cerr << "error: cannot use the cookie file '" << optarg << "': " << problem
                              << "\n";
                    options.exitNow = 1;
                    return options;
                }
                ::setenv("KEX_COOKIE", cookie.c_str(), 1);
                break;
            }
            case Option::Credits: // --credits
                std::cout << "Copyright (c) 2026 Akos Kovacs." << std::endl;
                {
                    options.exitNow = 0;
                    return options;
                }
            case Option::EmitAst: options.mode = Mode::EmitAst; break;
            case Option::EmitJs:
                options.mode = Mode::EmitProgram;
                options.backend = &kex::backend::backendFor(kex::backend::Kind::JavaScript);
                break;
            case Option::EmitLlvm:
                options.mode = Mode::EmitProgram;
                options.backend = &kex::backend::backendFor(kex::backend::Kind::Native);
                break;
            case Option::DumpHir:
                options.dumpHir = true;
                options.mode = Mode::Check;
                break;
            case Option::VerifyHir:
                options.verifyHir = true;
                options.mode = Mode::Check;
                break;
            case Option::PrintPasses: options.printPasses = true; break;
            case Option::Passes:
                kex::pass::passOptions().pipelines.insert_or_assign(
                    std::string(kex::pass::IRUnitLevel<kex::build::Program>::kName), optarg);
                break;
            case Option::PrintAfter: kex::pass::passOptions().printAfter.insert(optarg); break;
            case Option::PrintAfterAll: kex::pass::passOptions().printAfterAll = true; break;
            case Option::TimePasses: kex::pass::passOptions().timePasses = true; break;
            case Option::PrintPipelinePasses: options.printPipelinePasses = true; break;
            case Option::EmitSyntax: options.mode = Mode::EmitSyntax; break;
            case Option::AstFilename: options.astFilename = optarg; break;
            case Option::AstLocations: options.astLocations = true; break;
            case Option::Lsp:
#ifdef KEX_HAS_LSP
                options.mode = Mode::Lsp;
#else
                std::cerr << "error: LSP support is unavailable in this build\n";
                {
                    options.exitNow = 1;
                    return options;
                }
#endif
                break;
            case Option::SourceRoot: cliSourceRoots.emplace_back(optarg); break;
            case 'q': quietBuild = true; break;
            case Option::Progress: progressRequested = true; break;
            case Option::IamAi: iamAi = true; break;
            case Option::BuildPrelude: options.buildPreludeDir = optarg; break;
            case Option::BuildStdlib: options.buildStdlibDir = optarg; break;
            case Option::EvalEtf: options.evalRequest = true; break;
            case Option::SourceStdin: options.sourceFromStdin = true; break;
            case 'r':
                options.mode = Mode::Compile;
                options.compileRun = true;
                break;
            case 'n': options.skipCheck = true; break;
            case 'l': options.mode = Mode::Lex; break;
            case 'p': options.mode = Mode::Parse; break;
            case 'C': options.mode = Mode::Check; break;
            case 'c': options.mode = Mode::Compile; break;
            case 'R':
                options.mode = Mode::Run;
                options.compileRun = false;
                options.walkerRequested = true;
                break;
            case 'i': options.mode = Mode::Repl; break;
            case 'j':
                options.jsonOutput = true;
                // JSON carries the spans as data instead.
                kex::diagnostics::snippets = false;
                options.mode = Mode::Check;
                break;
            case 's':
                options.summaryMode = true;
                options.mode = Mode::Check;
                break;
            case Option::Skill: options.skillMode = true; break;
            case Option::Explain: options.explainCode = optarg; break;
            case Option::Features:
                options.featuresMode = true;
                options.mode = Mode::Check;
                break;
            case 't': options.dumpTypes = true; break;
            case 'E': options.mode = Mode::EmitCore; break;
            case 'e': options.evalCode.emplace_back(optarg); break;
            case 'U': options.usingModules.emplace_back(optarg); break;
            case Option::Init: options.initFile = optarg; break;
            case Option::BeamDir: options.beamDirs.push_back(optarg); break;
            case 'o':
                options.outputDir = optarg;
                options.outputDirExplicit = true;
                break;
            case 'K':
                options.completePrefix = optarg;
                options.mode = Mode::Complete;
                break;
            case 'h':
                printUsage(argv[0], std::cout);
                {
                    options.exitNow = 0;
                    return options;
                }
            case 'v':
                printVersion();
                {
                    options.exitNow = 0;
                    return options;
                }
            case Option::Info:
                printInfo();
                {
                    options.exitNow = 0;
                    return options;
                }
            case 'N': kex::color::enabled = false; break;
            case Option::Colors: kex::color::enabled = true; break;
            case Option::NoSnippets: kex::diagnostics::snippets = false; break;
            case Option::NoInspect: options.noInspect = true; break;
            default:
                printUsage(argv[0], std::cerr);
                {
                    options.exitNow = 1;
                    return options;
                }
        }
    }

#ifndef __EMSCRIPTEN__
    // Diagnostic codes link to oops.kex.run where styling is on and stderr,
    // where diagnostics go, is a terminal that is not `dumb`. KEX_HYPERLINKS=0
    // or =1 decides instead, for a parent that relays the output to a screen.
    // Without colors there are no links either way (color::link).
    {
        const char* term = std::getenv("TERM");
        kex::color::hyperlinks =
            isatty(STDERR_FILENO) && !(term && std::string_view(term) == "dumb");
        if (const char* links = std::getenv("KEX_HYPERLINKS"); links && *links) {
            kex::color::hyperlinks = std::string_view(links) != "0";
        }
    }
#endif

    if (options.evalRequest) {
        options.exitNow = kex::interpreter::runEvaluatorRequest();
        return options;
    }
    if (options.buildPreludeDir) {
        options.exitNow = buildPrelude(*options.buildPreludeDir, options.verifyHir);
        return options;
    }
    if (options.buildStdlibDir) {
        options.exitNow = kex::driver::buildStdlib(*options.buildStdlibDir);
        return options;
    }
    // `--features` checks only; -R just names the backend it reports.
    if (options.featuresMode) {
        options.mode = Mode::Check;
    }

    // No mode flag: BEAM. A file runs on the BEAM, and no file opens the BEAM
    // REPL (the `mode == Mode::Compile && compileRun` branch below). A wasm build
    // has no BEAM to run on — no erl, no runtime beams — so there the default
    // stays the tree-walk interpreter.
    if (options.mode == Mode::Unset) {
        options.backendDefaulted = true;
#ifdef __EMSCRIPTEN__
        options.mode = Mode::Run;
#else
        options.mode = Mode::Compile;
        options.compileRun = true;
#endif
    }
    return options;
}

// `kex -C`: checks the entry file the way the run and compile paths see it —
// with its companion and the project modules it uses merged in — and prints
// the diagnostics (as JSON, a summary, or one per line), then the types with
// `--dump-types`. Returns 0 when there were no errors.
auto checkEntry(
    const Options& options,
    const std::string& filepath,
    kex::ast::Program& program,
    const std::vector<kex::ParseDiagnostic>& parseDiagnostics) -> int {
    const auto& dumpTypes = options.dumpTypes;
    const auto& jsonOutput = options.jsonOutput;
    const auto& summaryMode = options.summaryMode;
    // A companion file's declarations are part of what this file means: a
    // `.spec.kex`'s base, and a `package.kex`'s manifest vocabulary. The run
    // and compile paths merge them before checking; do the same here, or
    // `kex -C` reports names the other two accept.
    const auto checkCompanion = mergeSpecBase(program, filepath);

    // ...and so are the project's OTHER modules. `mode == Mode::Run` and
    // `mode == Mode::Compile` both merge every module a `using` or a qualified
    // reference reaches before checking; this path did not, so it built its
    // checker from the prelude interface alone. A two-module program then
    // reported errors no other mode saw — a record declared in a sibling
    // module was an unknown name here, so a union declared alongside it
    // refused its own members and any annotation naming it went unverified.
    // The editor sees this too: the LSP checks the way `-C` does.
    {
        auto qualifiedModules = sourceModulesNamedBy(program);
        // PROJECT roots only. A stdlib module reached by `using FS` already
        // has a compiled interface, and merging its SOURCE on top of that adds
        // a second, unannotated candidate for every method it defines — enough
        // to switch off a mismatch report that the interface alone gets right
        // (spec/typestate_survives_standin.kex: writing through a read-only
        // FileHandle stopped being an error). The run and compile paths merge
        // the stdlib too, but they consume it for CODEGEN, where having the
        // source is the point.
        const auto projectRoots = kex::withoutStandardLibraryRoots(moduleRootsFor(filepath));
        resolveBeamDeps(program, projectRoots, &preludeSemanticInterfaces(), qualifiedModules);
    }

    // One sema, as runSemanticCheck: names (for the entry file and a spec's
    // base), module rules, purity and types.
    std::vector<std::string> checkedFiles{filepath};
    if (!checkCompanion.empty()) {
        checkedFiles.push_back(checkCompanion);
    }
    kex::semantic::Analyzer analyzer(&preludeSemanticInterfaces());
    configureFullCheck(analyzer, std::move(checkedFiles), filepath);
    // Checked for the default backend: a call that cannot work there warns.
    analyzer.setTargetBackends({kex::beamBackendTable()});
    // The parser's errors first: a program that parsed with recovery is
    // still checked, so one run reports both.
    std::vector<kex::semantic::Diagnostic> allDiags;
    for (const auto& parsed : parseDiagnostics) {
        allDiags.push_back(kex::diagnostics::fromParseDiagnostic(parsed));
    }
    bool ok = analyzer.analyze(program) && parseDiagnostics.empty();
    allDiags.insert(allDiags.end(), analyzer.diagnostics().begin(), analyzer.diagnostics().end());

    bool validationOk = true;
    if (ok) {
        for (const auto& d : taggedLiteralDiagnostics(program, analyzer, filepath)) {
            if (d.level == kex::semantic::Diagnostic::Level::Error) {
                validationOk = false;
            }
            allDiags.push_back(d);
        }
    }

    bool allOk = ok && validationOk;

    // `kex --features`: what the program reaches that the target backend
    // lacks (BEAM, or the walker with -R), from its call graph and that
    // backend's real intrinsic table (#856).
    if (options.featuresMode) {
        if (!allOk) {
            for (const auto& d : allDiags) {
                if (d.level == kex::semantic::Diagnostic::Level::Error) {
                    printSemanticDiagnostic(d);
                }
            }
            return 1;
        }
        std::vector<const kex::semantic::BackendTable*> tables;
        if (options.walkerRequested) {
            tables.push_back(&kex::interpreter::Evaluator::walkerBackendTable());
        } else if (const auto* beam = kex::beamBackendTable()) {
            tables.push_back(beam);
        }
        for (const auto* table : tables) {
            const auto calls = analyzer.unsupportedCalls(program, *table);
            const std::string name =
                table->backend == kex::names::kBeamBackend ? "BEAM" : "the walker (kex -R)";
            if (calls.empty()) {
                std::cout << name << ": everything this program reaches is supported\n";
                continue;
            }
            std::cout << name << ": " << calls.size()
                      << (calls.size() == 1 ? " call cannot work\n" : " calls cannot work\n");
            for (const auto& call : calls) {
                std::cout << "  " << call.location.file << ":" << call.location.line << ": "
                          << call.caller << " reaches "
                          << (call.module.empty() ? call.name : call.module + "." + call.name)
                          << ": " << call.reason << (call.guarded ? " (guarded)" : "")
                          << (call.handled ? " (its Error is handled)" : "") << "\n";
            }
        }
        return 0;
    }

    if (jsonOutput) {
        // Machine-readable JSON — one object per diagnostic
        std::cout << "[\n";
        for (size_t i = 0; i < allDiags.size(); i++) {
            const auto& d = allDiags[i];
            bool isErr = d.level == kex::semantic::Diagnostic::Level::Error;
            std::string hint = extractHint(d.message);
            std::cout << "  {\n"
                      << "    \"file\": \"" << jsonEscape(std::string(d.location.file)) << "\",\n"
                      << "    \"line\": " << d.location.line << ",\n"
                      << "    \"column\": " << d.location.column << ",\n"
                      << "    \"severity\": \"" << (isErr ? "error" : "warning") << "\",\n";
            if (const auto id = kex::diag::idOf(d.code); !id.empty()) {
                std::cout << "    \"code\": \"" << id << "\",\n"
                          << "    \"url\": \"" << jsonEscape(kex::diag::urlOf(d.code)) << "\",\n";
            }
            std::cout << "    \"message\": \"" << jsonEscape(d.message) << "\"";
            if (d.endLocation) {
                std::cout << ",\n"
                          << "    \"end_line\": " << d.endLocation->line << ",\n"
                          << "    \"end_column\": " << d.endLocation->column;
            }
            // The span as byte offsets into the file, end exclusive, and what
            // the text printer underlines beside it (kexhq/kex#657).
            const auto offsets = [](const kex::SourceLocation& at,
                                    const std::string& indent) -> std::string {
                if (at.startOffset < 0 || at.endOffset < at.startOffset) {
                    return {};
                }
                return ",\n" + indent + "\"start_offset\": " + std::to_string(at.startOffset) +
                       ",\n" + indent + "\"end_offset\": " + std::to_string(at.endOffset);
            };
            std::cout << offsets(d.location, "    ");
            if (!d.label.empty()) {
                std::cout << ",\n    \"label\": \"" << jsonEscape(d.label) << "\"";
            }
            if (!d.labels.empty()) {
                std::cout << ",\n    \"labels\": [\n";
                for (size_t labelIndex = 0; labelIndex < d.labels.size(); ++labelIndex) {
                    const auto& label = d.labels[labelIndex];
                    std::cout << "      {\n"
                              << "        \"file\": \""
                              << jsonEscape(std::string(label.location.file)) << "\",\n"
                              << "        \"line\": " << label.location.line << ",\n"
                              << "        \"column\": " << label.location.column << ",\n"
                              << "        \"message\": \"" << jsonEscape(label.message) << "\""
                              << offsets(label.location, "        ") << "\n"
                              << "      }" << (labelIndex + 1 < d.labels.size() ? "," : "") << "\n";
                }
                std::cout << "    ]";
            }
            if (!hint.empty()) {
                std::cout << ",\n    \"hint\": \"" << jsonEscape(hint) << "\"";
            }
            if (!d.notes.empty()) {
                std::cout << ",\n    \"notes\": [\n";
                for (size_t noteIndex = 0; noteIndex < d.notes.size(); ++noteIndex) {
                    const auto& note = d.notes[noteIndex];
                    std::cout << "      {\n"
                              << "        \"file\": \""
                              << jsonEscape(std::string(note.location.file)) << "\",\n"
                              << "        \"line\": " << note.location.line << ",\n"
                              << "        \"column\": " << note.location.column << ",\n"
                              << "        \"message\": \"" << jsonEscape(note.message) << "\"\n"
                              << "      }" << (noteIndex + 1 < d.notes.size() ? "," : "") << "\n";
                }
                std::cout << "    ]";
            }
            std::cout << "\n  }" << (i + 1 < allDiags.size() ? "," : "") << "\n";
        }
        std::cout << "]\n";
        return allOk ? 0 : 1;
    }

    if (summaryMode) {
        // Output the public API signatures of the file in Kex syntax.
        // Preserve nested namespaces so FS.File is not misrepresented as a
        // separate top-level File module.
        auto printAnnotation = [&](const kex::ast::TypeAnnotation& annotation, size_t depth) {
            std::cout << std::string(depth * 2, ' ') << (annotation.isFoul ? "foul " : "")
                      << annotation.name << " : ";
            if (annotation.type) {
                std::cout << typeText(*annotation.type);
            }
            std::cout << "\n";
        };
        std::function<void(const kex::ast::ModuleDef&, size_t)> printModule;
        printModule = [&](const kex::ast::ModuleDef& module, size_t depth) {
            const auto indent = std::string(depth * 2, ' ');
            const auto separator = module.name.rfind('.');
            const auto displayName = depth > 0 && separator != std::string::npos
                                         ? module.name.substr(separator + 1)
                                         : module.name;
            std::cout << indent << "module " << displayName << " do\n";
            for (const auto& item : module.body) {
                std::visit(
                    [&](const auto& ptr) {
                        using T = std::decay_t<decltype(*ptr)>;
                        if constexpr (std::is_same_v<T, kex::ast::TypeAnnotation>) {
                            printAnnotation(*ptr, depth + 1);
                        } else if constexpr (std::is_same_v<T, kex::ast::ModuleDef>) {
                            printModule(*ptr, depth + 1);
                        }
                    },
                    item);
            }
            std::cout << indent << "end\n";
        };

        for (const auto& item : program.items) {
            std::visit(
                [&](const auto& ptr) {
                    using T = std::decay_t<decltype(*ptr)>;
                    if constexpr (std::is_same_v<T, kex::ast::TypeAnnotation>) {
                        printAnnotation(*ptr, 0);
                    } else if constexpr (std::is_same_v<T, kex::ast::ModuleDef>) {
                        printModule(*ptr, 0);
                    }
                },
                item);
        }
        return allOk ? 0 : 1;
    }

    // Normal colored output
    for (const auto& d : allDiags) {
        printSemanticDiagnostic(d);
    }

    if (options.dumpHir || options.verifyHir) {
        const kex::hir::Program hir(program, analyzer);
        const auto& sites = hir.callSites();
        std::map<kex::hir::TargetKind, std::size_t> counts;
        for (const auto& site : sites) {
            counts[site.kind]++;
            if (options.dumpHir) {
                std::cout << site.expr->location.file << ":" << site.expr->location.line << ":"
                          << site.expr->location.column << "  "
                          << kex::hir::targetKindName(site.kind) << "  " << site.callee
                          << (site.target.empty() ? "" : "  -> " + site.target) << "\n";
            }
        }
        std::cerr << "call sites: " << sites.size() << " (";
        for (const auto kind : kex::hir::kTargetKinds) {
            std::cerr << (kind == kex::hir::kTargetKinds[0] ? "" : ", ")
                      << kex::hir::targetKindName(kind) << " " << counts[kind];
        }
        std::cerr << ")\n";
        if (options.verifyHir) {
            const auto problems = kex::hir::verify(hir);
            for (const auto& problem : problems) {
                std::cerr << problem << "\n";
            }
            if (!problems.empty()) {
                allOk = false;
            }
        }
    }

    if (dumpTypes) {
        // Collect and sort by source location so output is readable
        // top-to-bottom.
        const auto& tmap = analyzer.typeMap();
        std::vector<std::pair<const kex::ast::Expr*, kex::semantic::TypePtr>> entries(
            tmap.begin(), tmap.end());
        std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
            const auto& la = a.first->location;
            const auto& lb = b.first->location;
            if (la.line != lb.line) {
                return la.line < lb.line;
            }
            if (la.column != lb.column) {
                return la.column < lb.column;
            }
            // Nested expressions share a start position — `n * f(x)`
            // and its own left operand both begin at `n`. Without a
            // tiebreak their order comes from an unordered map, so two
            // runs of `-t` over one unchanged file could disagree.
            return kex::semantic::typeToString(a.second) < kex::semantic::typeToString(b.second);
        });
        for (const auto& [expr, type] : entries) {
            if (!type) {
                continue;
            }
            std::cout << expr->location.line << ":" << expr->location.column << "  "
                      << kex::semantic::typeToString(kex::semantic::undeterminedShown(type))
                      << "\n";
        }
    }

    if (allOk && !dumpTypes) {
        std::cout << "No errors found.\n";
    } else if (allOk) {
        std::cerr << "No errors found.\n";
    }

    return allOk ? 0 : 1;
}

// `kex -R`: runs the entry on the tree-walking interpreter, with its spec
// base and the project modules it uses merged in, after the same check
// `-c` runs (unless --no-check). Returns the program's exit status; a spec
// with a failing example exits 1.
// Whether the walker can run a `-e` script: it parses and checks as a
// program on its own, and the walker supports every call it reaches (as
// `--features -R` reports). Anything else, a `/with` line or a name only a
// project's modules give, leaves it to the BEAM session, which reports it
// as it always has.
auto walkerRunsScript(const std::string& script) -> bool {
    // The name the script is checked under: only this check sees it.
    const std::string kEvalFile = "<eval>";
    try {
        kex::Lexer lexer(script, kEvalFile);
        kex::Parser parser(lexer.tokenizeAll(), kEvalFile);
        auto program = parser.parseProgram();
        if (!parser.diagnostics().empty()) {
            return false;
        }
        kex::semantic::Analyzer analyzer(&preludeSemanticInterfaces());
        configureFullCheck(analyzer, {kEvalFile}, kEvalFile);
        if (!analyzer.analyze(program)) {
            return false;
        }
        const auto& walker = kex::interpreter::Evaluator::walkerBackendTable();
        return analyzer.unsupportedCalls(program, walker).empty();
    } catch (const std::exception&) {
        return false;
    }
}

auto runOnWalker(
    const Options& options,
    const std::string& filepath,
    kex::ast::Program& program,
    const std::vector<std::string>& scriptArgs,
    const ExpandProgram& expandParsedProgram) -> int {
    const auto& skipCheck = options.skipCheck;
    const auto& allowMocks = options.allowMocks;
    const auto& testReportMode = options.testReportMode;
    const auto& testFilters = options.testFilters;
    // `<name>.spec.kex` auto-loads `<name>.kex`'s declarations — merge them
    // into `program` BEFORE the semantic check, exactly as the BEAM path
    // above does. Loading them only into the Evaluator (as this path used to)
    // leaves the checker blind to the base file's types: spec/
    // json_parser.spec.kex's `JsonNull`/`JsonBool` come from examples/
    // json_parser.kex's `type Json`, and the checker rejected every one of
    // them as an undefined constructor before the program ever ran.
    const auto specBaseFile = mergeSpecBase(program, filepath);

    // Cross-file dependency resolution: walk `using` statements and
    // qualified module references, parse their source files, and merge
    // them into `program` so the checker AND the evaluator see every
    // declaration a project-local module makes — mirrors what `mode ==
    // "compile"` below already does for BEAM (see its own comment).
    // Without this, a call into a module declared in a different file
    // took the checker's lenient fallback instead of being verified
    // against that function's real signature: a qualified call typechecked
    // with any argument shape and only failed at runtime, and a bare call
    // typechecked only by accident, breaking outright the moment a
    // same-named prelude function also existed (docs/known-gaps.md,
    // "Cross-file `using` imports are barely type-checked").
    // PROJECT roots only, as `-C` merges: a stdlib module has its compiled
    // interface, and the evaluator loads its source when the program reaches it
    // (each such module checked as it loads). Merged here as source, the stdlib
    // was checked as the program's own modules, so a `using Net.HTTP, only:
    // [Router]` still reached `Server.localAddress` on the walker while `-C`
    // and BEAM refused it: one program, two languages.
    resolveBeamDeps(
        program, kex::withoutStandardLibraryRoots(moduleRootsFor(filepath)),
        &preludeSemanticInterfaces(), sourceModulesNamedBy(program));

    if (!expandParsedProgram(program, false)) {
        return 1;
    }

    // As the BEAM build does: a type error stops the run, and under
    // `--no-check` the analysis still runs, silently, for the decisions the
    // evaluator reads (the same ones lowering reads).
    kex::semantic::Analyzer runAnalyzer(&preludeSemanticInterfaces());
    // Checked for the walker it runs on (#856).
    runAnalyzer.setTargetBackends({&kex::interpreter::Evaluator::walkerBackendTable()});
    if (skipCheck) {
        runAnalyzer.analyze(program);
    } else {
        int typeErrors = 0;
        if (!runSemanticCheck(program, filepath, &runAnalyzer, specBaseFile, &typeErrors)) {
            printAborted(
                errorCountPhrase(typeErrors, "type") +
                ". Fix them before running, or skip the check with --no-check.");
            return 1;
        }
    }

    kex::interpreter::Evaluator evaluator(&preludeSemanticInterfaces());
    evaluator.setArgs(scriptArgs);
    evaluator.setModuleRoots(moduleRootsFor(filepath));
    // Mock.* is denied by default — a spec earns it by being a spec, and
    // anything else has to say --allow-mocks (issue #144).
    evaluator.setMocksAllowed(allowMocks || isSpecEntry(filepath));
    evaluator.setTestReportMode(testReportMode);
    evaluator.setTestFilters(testFilters);
    // The checked program, read by the evaluator as lowering reads it.
    // Declared out here so it outlives the evaluator that borrows from it.
    const kex::hir::Program hir(program, runAnalyzer);
    evaluator.setProgram(&hir);

    // The Kex-written stdlib is loaded by the Evaluator's constructor
    // (loadPrelude), so no explicit load is needed here.

    // The spec base file's declarations were merged into `program` above
    // (before the semantic check), so there is nothing extra to load here —
    // and `program` owns those nodes for as long as the evaluator needs the
    // raw `const ast::FunctionDef*` pointers it keeps into them.
    auto result = evaluator.execute(program);
    // A failing spec is a failing run. Checked before the program's own
    // return value because a spec file has none — it ends on the summary
    // line — and without this `kex some.spec.kex` exited 0 no matter how
    // many `it` blocks failed, which is what made every downstream `tey
    // test` and CI job green on a red suite.
    if (evaluator.testsFailed() > 0) {
        return 1;
    }
    // A program sets its exit status with `System.exit`, as on BEAM. Taken
    // from `main`'s last value, `3.times do ... end` exited 3 on the walker
    // and 0 on BEAM (found by `make fuzz-metamorphic`).
    (void)result;
    return 0;
}

// The index of the program's first argument: everything after its file, at
// `file`. One `--` directly after the file still only separates them, as it
// did while kex read options past the file (kexhq/kex#654): Tey and scripts
// written then pass `kex app.kex -- args`, and an older toolchain still needs
// it there.
auto firstProgramArgument(int argc, char* argv[], int file) -> int {
    return file + 1 < argc && std::string_view(argv[file + 1]) == "--" ? file + 2 : file + 1;
}

int main(int argc, char* argv[]) {
    auto options = parseCommandLine(argc, argv);
    kex::crash::rememberCommandLine(reportedCommandLine(argc, argv, optind));
    if (options.exitNow) {
        return *options.exitNow;
    }
    // From here a crash says it is the compiler's bug, and where to report it.
    // After the command line, which decides colors and hyperlinks.
    kex::crash::installCrashHandlers();
    // KEX_DEBUG_CRASH=internal or =abort fails on purpose, so that what the
    // user sees then can be tested (tests/crash_report_test.cxx).
    if (const char* crash = std::getenv("KEX_DEBUG_CRASH"); crash && *crash) {
        if (std::string_view(crash) == "abort") {
            std::abort();
        }
    }
    // The opt-in standard library is described by the checker, as a build of a
    // program using it describes it, for every check, run and the editor alike.
    kex::driver::registerCheckedStdlibInterfaces();
    // A call that passes the standard library a block may copy the callee.
    useStandardLibrarySpecializations(!emitsOtherBackend(options.mode));
    // A pipeline the user wrote is checked before anything runs.
    if (const auto problem = checkPassPipeline()) {
        std::cerr << "kex: " << *problem << "\n";
        return 2;
    }
    if (emitsOtherBackend(options.mode) && options.skipCheck) {
        // They store a value by the type the checker gave it.
        std::cerr << "error: --no-check cannot be used with --emit-js or --emit-llvm\n";
        return 2;
    }
    if (options.printPipelinePasses) {
        std::cout << buildPipelineText() << "\n";
        return 0;
    }
    if (options.printPasses) {
        printCompilePipeline(std::cout);
        return 0;
    }
    auto& mode = options.mode;
    auto& skipCheck = options.skipCheck;
    auto& completePrefix = options.completePrefix;
    auto& outputDir = options.outputDir;
    auto& astFilename = options.astFilename;
    auto& outputDirExplicit = options.outputDirExplicit;
    auto& replEval = options.replEval;
    // The session's script, in this order: the `--using` lines, the `--init`
    // file, then each `--eval`. Every one is entered as its own lines, as if
    // typed, so a multi-line block or a `/with` works in any of them.
    std::string evalScript;
    {
        auto queueLines = [&evalScript](const std::string& text) {
            std::istringstream source(text);
            for (std::string line; std::getline(source, line);) {
                queueReplScriptLine(line);
                evalScript += line + "\n";
            }
        };
        for (const auto& module : options.usingModules) {
            queueReplScriptLine("using " + module);
            evalScript += "using " + module + "\n";
        }
        if (!options.initFile.empty()) {
            std::error_code ec;
            if (!std::filesystem::is_regular_file(options.initFile, ec)) {
                std::cerr << "error: --init: " << options.initFile << ": no such file\n";
                return 1;
            }
            queueLines(readFile(options.initFile));
        }
        for (const auto& code : options.evalCode) {
            queueLines(code);
        }
        replEval =
            !options.usingModules.empty() || !options.initFile.empty() || !options.evalCode.empty();
        // `-e` runs its code and exits, as `ruby -e` does: no banner, no
        // prompt and no `=> value` echo, and the terminal is never read.
        if (!options.evalCode.empty()) {
            setReplScriptOnly(true);
            options.noInspect = true;
        }
    }
    auto& compileRun = options.compileRun;
    auto& skipPrelude = options.skipPrelude;
    auto& collapseReport = options.collapseReport;

    // A persistent `kex -c` build shows its steps; a run shows them on request,
    // since its stderr is the program's own.
    buildProgress.enabled =
        !quietBuild && (progressRequested || (mode == Mode::Compile && !compileRun));

#ifndef __EMSCRIPTEN__
    // The BEAM runtime is a child process, so carry the CLI color choice over
    // explicitly. Console constants and the spec reporter share this setting.
    setenv("KEX_COLORS", kex::color::enabled ? "1" : "0", 1);
    // Runtime services that invoke the compiler (currently Kex.AST) must use
    // the toolchain that launched this process, not an unrelated `kex` found
    // earlier on PATH. Preserve an explicit override for embedding/tests.
    if (const char* configured = std::getenv("KEX"); !configured || !*configured) {
        const auto currentExecutable =
            kex::executableDirectory() / std::filesystem::path(argv[0]).filename();
        setenv("KEX", currentExecutable.string().c_str(), 0);
    }
#endif

    setDefaultScanCache();
    // One build or check, over files that stay as they are while it runs. Not
    // the REPL or the language server, which see files change.
    const bool oneBuild =
        !replEval && optind < argc &&
        (mode == Mode::Check || mode == Mode::Compile || mode == Mode::Run || mode == Mode::Unset ||
         mode == Mode::EmitCore || mode == Mode::Expand || emitsOtherBackend(mode));
    kex::compiled::setReuseCollapses(oneBuild);
    g_memoizeDependencyExpansion = oneBuild;
    kex::module::Resolver::setCaching(oneBuild);
    // Everything this build reads, for the run cache by entry.
    if (oneBuild) {
        buildRecorder.emplace();
    }
    // What the build was asked for, as written: part of that cache's key.
    // getopt has moved every option in front of the file by now.
    std::string buildFlags;
    for (int i = 1; i < optind; i++) {
        buildFlags += std::string(argv[i]) + "\n";
    }

    if (mode == Mode::Lsp) {
#ifdef KEX_HAS_LSP
        return kex::lsp::run(std::cin, std::cout, prebuiltRuntimeBeamDir());
#endif
    }

    if (mode == Mode::Complete) {
        return printCompletions(completePrefix, optind < argc ? argv[optind] : nullptr);
    }

    // `--explain KEXET-0001`: the registry's entry for a diagnostic code.
    // `--explain all` lists every code; with `--json` either answers in JSON,
    // for tools such as the site that explains the codes.
    if (options.explainCode) {
        if (*options.explainCode == "all") {
            if (options.jsonOutput) {
                std::cout << kex::diag::catalogJson();
                return 0;
            }
            for (const auto& entry : kex::diag::entries()) {
                std::cout << entry.id << "  " << entry.name << "\n";
            }
            return 0;
        }
        const auto* found = kex::diag::find(*options.explainCode);
        if (!found) {
            std::cerr << "kex: no diagnostic has the code `" << *options.explainCode << "`\n";
            return 1;
        }
        if (options.jsonOutput) {
            std::cout << kex::diag::entryJson(*found) << "\n";
            return 0;
        }
        std::cout << found->id << ": " << found->name << "\n\n"
                  << "  " << found->english << "\n\n"
                  << kex::diag::urlOf(found->code) << "\n";
        return 0;
    }

    // `--skill` prints the guide, `--skill <topic>` one part of it. Neither
    // reads a source file, so both answer before anything looks for one.
    if (options.skillMode) {
        const std::string_view wanted =
            optind < argc ? std::string_view(argv[optind]) : kex::skill::kGuideTopic;
        if (const auto* topic = kex::skill::findTopic(wanted)) {
            std::cout << topic->text;
            return 0;
        }
        std::cerr << "kex: --skill has no topic `" << wanted << "`. It has:";
        for (const auto& topic : kex::skill::topics()) {
            if (topic.name != kex::skill::kGuideTopic) {
                std::cerr << " " << topic.name;
            }
        }
        std::cerr << "\n";
        return 1;
    }

    // `-s` with a name rather than a source file asks the standard library
    // about itself; with nothing at all it lists what there is to ask about.
    if (options.summaryMode && !replEval &&
        (optind >= argc || !std::string_view(argv[optind]).ends_with(".kex"))) {
        const auto index = kex::help::ApiIndex::fromStandardLibrary(std::cerr);
        if (index.empty()) {
            std::cerr << "error: the standard library sources were not found\n";
            return 1;
        }
        if (optind >= argc) {
            index.printOverview(std::cout);
            return 0;
        }
        return index.printTopic(argv[optind], std::cout, std::cerr) ? 0 : 1;
    }

    // -R or -i takes the tree-walk REPL, as -R takes the interpreter for a file.
    if (replEval &&
        (optind < argc || !((mode == Mode::Compile && compileRun) || mode == Mode::Run ||
                            mode == Mode::Repl || mode == Mode::BeamRepl))) {
        std::cerr << "error: --eval, --init and --using run in a REPL session, so they "
                     "take no file and no other mode (-R or -i for the tree-walk "
                     "interpreter)\n";
        return 1;
    }

    if (optind >= argc && mode != Mode::Repl) {
        // No file — enter REPL mode (the BEAM REPL by default, the tree-walk
        // REPL for -i and for the other non-BEAM modes)
        if (mode == Mode::Compile && compileRun) {
            // `-e` with no backend flag: the walker when it supports all the
            // code reaches, which spares starting a VM and loading Erlang's
            // compiler (about 150 ms of a one-line run); BEAM otherwise.
            const bool walker = !options.evalCode.empty() && options.backendDefaulted &&
                                options.beamDirs.empty() && walkerRunsScript(evalScript);
            mode = walker ? Mode::Repl : Mode::BeamRepl;
        } else if (mode != Mode::BeamRepl) {
            mode = Mode::Repl;
        }
    }

    if (!options.beamDirs.empty() && mode != Mode::BeamRepl) {
        std::cerr << "error: --beam-dir starts the BEAM REPL; give no file and no -i\n";
        return 1;
    }

    // A REPL loads the prebuilt standard library as it starts, outside the
    // file path's handler below: a stale one is said as for a file.
    try {
        if (mode == Mode::BeamRepl) {
            return runBeamRepl(skipPrelude, !options.noInspect, options.beamDirs);
        }
        if (mode == Mode::Repl) {
            return runWalkerRepl(skipPrelude, !options.noInspect);
        }
    } catch (const kex::StaleStandardLibrary& stale) {
        reportStaleStandardLibrary(stale);
        return 1;
    }

    std::string filepath = argv[optind];
    std::optional<kex::driver::IamAi> narration;
    if (const char* env = std::getenv("KEX_IAM_AI"); env && *env && std::string_view(env) != "0") {
        iamAi = true;
    }
    if (iamAi && mode == Mode::Compile && !compileRun) {
        narration.emplace(filepath, outputDir);
    }
    const int firstProgramArg = firstProgramArgument(argc, argv, optind);
    kex::module::Resolver::setEntryFile(filepath);
#ifndef __EMSCRIPTEN__
    // A spec says it is one to what it runs, the BEAM child included, so a
    // framework can pick its test settings without being told: Metro's
    // environment is `test` under it unless METRO_ENV says otherwise.
    if (isSpecEntry(filepath)) {
        setenv("KEX_TEST", "1", 0);
    }
#endif

    const bool compiledInput =
        filepath.size() > 5 && filepath.compare(filepath.size() - 5, 5, ".beam") == 0;
    // Every other mode reads Kex SOURCE. Handed a compiled module, `-c` used to
    // fall into the run path below and execute it, and the source-reading modes
    // parsed BEAM bytes as program text (kexhq/kex#85).
    if (compiledInput && !(mode == Mode::Compile && compileRun)) {
        std::cerr << "error: " << filepath
                  << " is a compiled BEAM module, not Kex source — run it with "
                     "`kex "
                  << filepath << "`, or pass the .kex file it was built from\n";
        return 1;
    }

    // `kex file.kx.beam [args]` or `kex file.beam [args]` — run a compiled BEAM
    // module.
    if (compiledInput) {
        return runCompiledBeam(
            filepath, options, std::vector<std::string>(argv + firstProgramArg, argv + argc));
    }

    // Reject non-.kex files before trying to parse them.
    if (filepath.size() < 4 || filepath.compare(filepath.size() - 4, 4, ".kex") != 0) {
        std::cerr << "error: " << filepath << ": expected a .kex source file\n";
        return 1;
    }

    std::string source;
    if (options.sourceFromStdin) {
        auto framed = kex::readStdinFrame();
        if (!framed) {
            std::cerr << "error: --source-stdin: standard input ended before the source did\n";
            return 1;
        }
        source = std::move(*framed);
    } else {
        source = readFile(filepath);
    }
    // Kept around (the lexer below consumes `source` with std::move) so the
    // BEAM `--run` path can use the entry file's ORIGINAL bytes as part of a
    // run-result cache key (kexhq/kex#323) — see `runCacheKeyFor`.
    const std::string entryRawSourceForCache = source;
    // An empty file is an empty program, which the checker warns about. A file
    // that could not be opened stops here — readFile has already said why.
    if (source.empty() && !options.sourceFromStdin &&
        !(std::filesystem::is_regular_file(filepath) && std::ifstream(filepath))) {
        return 1;
    }

    // Honour `# kex: no-check` pragma in the first few lines — any file that
    // contains it is treated as if --no-check was passed on the command line.
    {
        std::istringstream ss(source);
        std::string line;
        for (int ln = 0; ln < 10 && std::getline(ss, line); ++ln) {
            if (line.find("# kex: no-check") != std::string::npos) {
                skipCheck = true;
                break;
            }
        }
    }

    // Everything after the script path is the script's own argument list,
    // exposed to Kex code via `main(args) do ... end`.
    std::vector<std::string> scriptArgs;
    for (int i = firstProgramArg; i < argc; i++) {
        scriptArgs.push_back(argv[i]);
    }

    // --emit-syntax reprints the source from its tokens, and --emit-ast reads
    // doc comments out of their trivia, so both keep the text (and
    // --emit-syntax the token list) that the lexer and parser below consume.
    const std::string syntaxSource =
        mode == Mode::EmitSyntax || mode == Mode::EmitAst ? source : std::string{};
    kex::Lexer lexer(std::move(source), filepath);
    auto tokens = lexer.tokenizeAll();
    const auto syntaxTokens = mode == Mode::EmitSyntax ? tokens : std::vector<kex::Token>{};
    const auto astDocs = mode == Mode::EmitAst ? kex::ast::extractDocComments(tokens, syntaxSource)
                                               : std::unordered_map<int, std::string>{};

    if (mode == Mode::Lex) {
        for (const auto& token : tokens) {
            std::cout << token.location.line << ":" << token.location.column << "  "
                      << kex::tokenTypeName(token.type);
            if (!token.value.empty()) {
                std::cout << "  [" << token.value << "]";
            }
            std::cout << "\n";
        }
        return 0;
    }

    try {
        if (const char* crash = std::getenv("KEX_DEBUG_CRASH");
            crash && std::string_view(crash) == "internal") {
            throw std::runtime_error("KEX_DEBUG_CRASH asked for an internal error");
        }
        kex::Parser parser(std::move(tokens), filepath);
        auto program = parser.parseProgram();

        // In --run and --compile/-R modes, print parse errors and abort —
        // the check has not run yet at this point, so this is the only
        // place that can report them cleanly. Without this, --compile/-R
        // fell through to runSemanticCheck, which reported the exact same
        // underlying parse error but mislabeled
        // as "fix type errors" — confusing for something that's actually a
        // syntax error (see spec/error_if_with_do.kex, a real regression
        // case). In --check mode checkEntry reports them with the check's
        // own diagnostics; printing here would duplicate every message.
        if (!parser.diagnostics().empty() &&
            (mode == Mode::Run || mode == Mode::Compile || mode == Mode::EmitAst ||
             mode == Mode::EmitSyntax || mode == Mode::Parse || mode == Mode::Expand ||
             mode == Mode::EmitCore || emitsOtherBackend(mode))) {
            if (mode == Mode::EmitAst || mode == Mode::EmitSyntax) {
                const auto& diagnostic = parser.diagnostics().front();
                const auto logicalFilename = astFilename.empty() ? filepath : astFilename;
                kex::beam::TermBuilder builder;
                auto location = builder.record(
                    "Location",
                    {
                        {"file", builder.string(logicalFilename)},
                        {"line", builder.integer(int64_t{diagnostic.location.line})},
                        {"column", builder.integer(int64_t{diagnostic.location.column})},
                        {"startOffset", builder.integer(int64_t{diagnostic.location.startOffset})},
                        {"endOffset", builder.integer(int64_t{diagnostic.location.endOffset})},
                    });
                auto error = builder.record(
                    "ParseError", {
                                      {"message", builder.string(diagnostic.message)},
                                      {"location", builder.just(std::move(location))},
                                  });
                auto result = builder.variant("Error", "Result", {std::move(error)});
                auto bytes = kex::beam::encodeEtf(result);
                std::cout.write(
                    reinterpret_cast<const char*>(bytes.data()),
                    static_cast<std::streamsize>(bytes.size()));
                return 0;
            }
            for (const auto& pd : parser.diagnostics()) {
                printParseDiagnostic(pd);
            }
            printAborted(
                errorCountPhrase(static_cast<int>(parser.diagnostics().size()), "syntax") +
                ". Fix them before " +
                (mode == Mode::Run || compileRun
                     ? "running"
                     : (mode == Mode::Parse || mode == Mode::Expand ? "parsing" : "compiling")) +
                ".");
            return 1;
        }

        if (mode == Mode::Parse) {
            printAst(program);
            return 0;
        }

        if (mode == Mode::EmitSyntax) {
            kex::beam::TermBuilder builder;
            auto tree = kex::ast::buildSyntaxTree(
                builder, syntaxTokens, syntaxSource, parser.syntaxSpans());
            if (!tree) {
                std::cerr << "error: " << filepath
                          << ": the source could not be divided among its tokens\n";
                return 1;
            }
            auto bytes = kex::beam::encodeEtf(*tree);
            std::cout.write(
                reinterpret_cast<const char*>(bytes.data()),
                static_cast<std::streamsize>(bytes.size()));
            return 0;
        }
        if (mode == Mode::EmitAst) {
            kex::beam::TermBuilder builder;
            kex::ast::Converter converter(builder);
            converter.setLocated(options.astLocations);
            auto bytes = kex::beam::encodeEtf(
                converter.program(program, astFilename.empty() ? filepath : astFilename, astDocs));
            if (outputDirExplicit) {
                std::ofstream output(outputDir, std::ios::binary);
                if (!output) {
                    std::cerr << "error: cannot open AST output file: " << outputDir << "\n";
                    return 1;
                }
                output.write(
                    reinterpret_cast<const char*>(bytes.data()),
                    static_cast<std::streamsize>(bytes.size()));
            } else {
                std::cout.write(
                    reinterpret_cast<const char*>(bytes.data()),
                    static_cast<std::streamsize>(bytes.size()));
            }
            return 0;
        }

        // Compile-time expansion of `compiled do` blocks. Deliberately the ONE
        // place every mode passes through, right after parsing and before any
        // semantic pass — so --check, --run, --compile, --emit-core and -R can
        // never disagree about what the program contains.
        //
        // Note for when this stops being an identity pass: the BEAM path also
        // merges a `.spec.kex` base file's declarations into program.items further
        // down, and resolveBeamDeps pulls in dependency modules. Those items are
        // parsed AFTER this point, so their own `compiled` blocks would not be
        // expanded here — they need either their own expand() call at load time or
        // a second pass once the program is fully assembled.
        auto expandParsedProgram = [&](kex::ast::Program& target, bool reportCollapse) -> bool {
            std::vector<kex::semantic::Diagnostic> expandDiagnostics;
            std::vector<kex::compiled::CollapseNote> collapseNotes;
            kex::compiled::ExpandOptions expandOptions;
            // Kex.embed(...) resolves relative to the ENTRY file, even on the
            // later calls below where dependency modules have been merged into
            // `target` — a Kex.embed inside a dependency module's own source
            // resolves against the wrong directory until per-declaration source
            // provenance exists (the same gap this function's own comment notes
            // for compiled blocks in merged-in modules).
            expandOptions.sourcePath = filepath;
            expandOptions.moduleRoots = moduleRootsFor(filepath);
            expandOptions.interfaces = &preludeSemanticInterfaces();
            setScanCache(expandOptions);
            if (reportCollapse) {
                expandOptions.report = &collapseNotes;
            }
            const bool expanded = kex::compiled::expand(target, expandDiagnostics, expandOptions);
            if (reportCollapse) {
                // What the build was made with: compile-time code may have
                // read these (kexhq/kex#1059).
                if (!kex::buildArgs().empty()) {
                    std::cerr << kex::color::apply(kex::color::bold)
                              << "build args:" << kex::color::apply(kex::color::reset);
                    for (const auto& [name, value] : kex::buildArgs()) {
                        std::cerr << " " << name << "=" << value;
                    }
                    std::cerr << "\n";
                }
                printCollapseReport(collapseNotes);
            }
            for (const auto& diagnostic : expandDiagnostics) {
                printSemanticDiagnostic(diagnostic);
            }
            if (!expanded) {
                printAborted("compile-time expansion failed.");
                return false;
            }
            return true;
        };
        if (!expandParsedProgram(program, collapseReport)) {
            return 1;
        }

        if (mode == Mode::Expand) {
            printAst(program);
            return 0;
        }

        if (mode == Mode::Compile || mode == Mode::EmitCore || emitsOtherBackend(mode)) {
            const int status = compileToBeam(
                options, filepath, program, scriptArgs, entryRawSourceForCache, buildFlags);
            if (narration) {
                narration->finish(status);
            }
            return status;
        }

        if (mode == Mode::Run) {
            return runOnWalker(options, filepath, program, scriptArgs, expandParsedProgram);
        }
        return checkEntry(options, filepath, program, parser.diagnostics());
    } catch (const kex::StaleStandardLibrary& stale) {
        reportStaleStandardLibrary(stale);
        return 1;
    } catch (const std::exception& e) {
        // The program's own failure is an error of the program: said as one,
        // as BEAM says it (src/driver/compile.cxx). Anything else is the
        // compiler's, reported with what to file, even while a program runs:
        // calling every run-time error internal hid the real ones among them.
        const bool programFailed = dynamic_cast<const kex::interpreter::ProgramError*>(&e) ||
                                   dynamic_cast<const kex::interpreter::TryException*>(&e);
        std::cerr << kex::color::apply(kex::color::bold) << kex::color::apply(kex::color::red)
                  << (programFailed ? "Error:" : "Internal error:")
                  << kex::color::apply(kex::color::reset) << " " << kex::names::unmarked(e.what())
                  << "\n";
        if (!programFailed) {
            std::cerr << kex::crash::internalErrorReport(e.what());
        }
        return 1;
    }

    return 0;
}
