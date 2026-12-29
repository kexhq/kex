#include "server.hxx"
#include "../common/name_case.hxx"

#include "../common/completion.hxx"
#include "../common/prelude_interfaces.hxx"
#include "../common/prelude_loader.hxx"
#include "../common/version.hxx"
#include "../help/api_help.hxx"
#include "../hir/compile_time.hxx"
#include "../ast/walk.hxx"
#include "../lexer/lexer.hxx"
#include "../parser/parser.hxx"
#include "../semantic/analyzer.hxx"
#include "../semantic/completion_at.hxx"
#include "workspace.hxx"
#include "../semantic/types.hxx"
#include "../common/type_def_utils.hxx"
#include "../module/discovery.hxx"
#include "../semantic/module_rules.hxx"
#include "../module/resolver.hxx"
#include "../module/shadowing.hxx"
#include "../validation/tag_validator.hxx"
#include "expanded_files.hxx"
#include "ket_template.hxx"
#include "snippets.hxx"
#include "tey_roots.hxx"

#include <lsp/connection.h>
#include <lsp/io/stream.h>
#include <lsp/messagehandler.h>
#include <lsp/messages.h>

#include <algorithm>
#include <tuple>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <istream>
#include <iterator>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

namespace kex::lsp {
namespace {

using semantic::completionQualifierForType;
using semantic::DotReceiver;
using semantic::scanDotReceiver;

struct Document {
    struct HoverEntry {
        unsigned int line = 0;
        unsigned int byteColumn = 1;
        unsigned int byteLength = 0;
        std::string detail;
        std::string documentationKey;
        // Where the function a call selected is declared (Signature::declaredAt):
        // its documentation is read there. `declaredLine` 0 when unknown.
        std::string declaredFile;
        int declaredLine = 0;
        bool completeDetail = false;
        // A name a `let`, a parameter or a pattern binds here: declares nothing
        // another file documents.
        bool localBinding = false;
        // A function call, recorded at its callee's name: `detail` is what the
        // call answers, not the callee's type.
        bool callResult = false;
        // For a selected call: each named parameter's type and the result's, as
        // `detail` shows them. The documentation writes the declaration's.
        std::unordered_map<std::string, std::string> parameterTypes;
        std::string resultType;
    };

    // Where a typed expression ENDS, and what to complete against there.
    // `localReceiverTypes` is keyed by name, so it can only answer for
    // receivers that are plain identifiers — `box.` completes, `makeBox(3).`
    // and a chain continued on the next line do not, because there is no name
    // to look up. These spans answer positionally instead, which is what a
    // call result or a multi-line builder chain needs.
    // Where a completable expression STARTS -> what to complete against.
    // Keyed by start because that is what the AST records (nodes carry no end
    // position) and what a backwards scan from the cursor can recover.
    static auto receiverKey(unsigned int line, unsigned int byteColumn) -> uint64_t {
        return (static_cast<uint64_t>(line) << 32) | byteColumn;
    }

    std::string path;
    std::string text;
    int version = 0;
    // The files whose declarations are checked as part of this one (a spec's
    // base, a manifest's vocabulary): one program with it.
    std::vector<std::string> companions;
    // Non-empty exactly for a `.ket` template: `text` above is then the
    // SYNTHETIC Kex source `ket::translate` produced (what the rest of this
    // struct, and the analyzer, actually see), and `ketOriginalText` is the
    // real `.ket` bytes the client is editing. `ketSegments` maps between
    // them so diagnostics can point back at the template (kexhq/kex#317).
    std::string ketOriginalText;
    std::vector<kex::lsp::ket::Segment> ketSegments;
    std::vector<HoverEntry> hoverEntries;
    std::vector<HoverEntry> selectedCallEntries;
    std::unordered_map<std::string, std::string> localReceiverTypes;
    std::unordered_map<uint64_t, std::string> receiverSpans;
    // From the last good check: where the local a name use means is bound
    // (use -> binding, both at the name), and where locals are bound.
    std::unordered_map<uint64_t, std::pair<int, int>> localDefinitions;
    std::unordered_set<uint64_t> bindingSites;
    // Field reads (`point.x`, ``), at the field name: the record the
    // checker read the field of.
    std::unordered_map<uint64_t, std::string> fieldReads;
    // The same reads as hover shows them, from the type the checker gave the
    // read (`x : Integer`).
    std::unordered_map<uint64_t, std::string> fieldReadTypes;
    // Keys of record constructions (`x` in `Point { x: 1 }`), at the key: the
    // field as hover shows it (`x : Integer`). Their records are in
    // fieldReads, which navigation reads alike.
    std::unordered_map<uint64_t, std::string> recordKeys;
    // Type names written in annotations, at the name: the type the checker
    // resolved each to (`This` in `make Box` is `Box`).
    std::unordered_map<uint64_t, std::string> typeReferences;
    // The same references' identities: the declared name a written one
    // resolved to (`Shapes.Circle` for `Circle` under `using Shapes`).
    std::unordered_map<uint64_t, std::string> typeIdentities;
    // The written names the checker resolved to a type letter (`B` in
    // `-> Tagged<B, E>`): the declaration's own parameter, whatever else in
    // scope shares the spelling (Units.Data's byte unit `B`, Math.E).
    std::unordered_set<uint64_t> typeLetters;
    // The names after `implement:`, at each: the trait the checker resolved.
    std::unordered_map<uint64_t, std::string> implementedTraits;
    // The modules the `using`s in force bring in, per scope the checker kept,
    // and where each scope's expressions start: what a word is written under.
    std::vector<std::unordered_set<std::string>> scopeModules;
    std::vector<std::tuple<int, int, std::size_t>> scopePositions;
    // A slot's `Reply<T>`, at `Reply`: its payload and the serving state its
    // `new` installs, as the checker resolved them.
    std::unordered_map<uint64_t, std::pair<std::string, std::string>> replyContracts;
    // Calls the checker decided are a type's own `make` function (`box.render`),
    // at the function name: that type, as the checker names it.
    std::unordered_map<uint64_t, std::string> ownDotCalls;
    // The first name of a module path (`URL` in `URL.parse` under `using
    // URI`), at that name: the module the checker resolved it to.
    std::unordered_map<uint64_t, std::string> moduleReferences;
    // Whether the last analysis checked the buffer: while it does not (an
    // unfinished `lines.`), what navigation the checker last gave is kept, and
    // a name it has no answer for is looked for in the text.
    bool checked = true;
    // Receivers that needed the full re-analysis, by start offset. A call
    // result (`Date.of(2026, 7, 30).weekday`) has no recorded span, and an
    // editor asks about the same site repeatedly — once per keystroke during
    // completion. Dropped whenever the text changes, so it cannot go stale.
    mutable std::unordered_map<size_t, std::string> recoveredReceivers;
    // The checker's member completions for the buffer last asked about, as
    // re-checked (the member being typed removed): an editor asks again at
    // every keystroke of the member's name, and that buffer is the same each
    // time. Only the prefix filter differs.
    struct MemberAnswer {
        std::string checkedText;
        size_t receiverStart = 0;
        std::vector<::lsp::CompletionItem> items;
    };
    mutable std::optional<MemberAnswer> memberAnswer;
    // The same for a bare name: the checker's names in reach where the
    // word being typed starts, for the buffer without that word.
    struct BareAnswer {
        std::string checkedText;
        size_t wordStart = 0;
        std::vector<std::string> names;
    };
    mutable std::optional<BareAnswer> bareAnswer;
    std::unordered_map<std::string, std::vector<std::string>> documentation;
    // What a function needs, shown at the end of its head as an inlay hint:
    // requirements are written nowhere in the source (§9 of
    // docs/typechecker-hm-plan.md, kexhq/kex#143).
    struct CapabilityHint {
        unsigned int line = 0; // 0-based, of the function's head
        std::string label;     // "requires Clock, FS.File"
    };
    std::vector<CapabilityHint> capabilityHints;
};

class Iostream final : public ::lsp::io::Stream {
public:
    Iostream(std::istream& input, std::ostream& output) : m_input(input), m_output(output) {}

    void read(char* buffer, std::size_t size) override {
        m_input.read(buffer, static_cast<std::streamsize>(size));
        if (m_input.bad()) {
            throw ::lsp::io::Error("failed to read LSP input");
        }
    }

    void write(const char* buffer, std::size_t size) override {
        m_output.write(buffer, static_cast<std::streamsize>(size));
        m_output.flush();
        if (!m_output) {
            throw ::lsp::io::Error("failed to write LSP output");
        }
    }

private:
    std::istream& m_input;
    std::ostream& m_output;
};

auto uriPath(const ::lsp::DocumentUri& uri) -> std::string {
    return uri.isFileUri() ? uri.fsPath() : uri.toString();
}

void appendRoot(std::vector<std::string>& roots, std::string root) {
    if (std::find(roots.begin(), roots.end(), root) == roots.end()) {
        roots.push_back(std::move(root));
    }
}

// A document's sibling modules, parsed and kept alive.
struct ProjectModules {
    std::vector<std::string> paths;
    std::vector<std::unique_ptr<ast::Program>> programs;
    // A used module's `main` or bare top-level statement, reported in the
    // document at the `using` that reached it: a program has one `main`.
    std::vector<semantic::Diagnostic> diagnostics;
};

// Where `module` is first named by a `using` in `program`; nullopt when it is reached only by a qualified name.
auto usingLocationOf(const ast::Program& program, const std::string& module)
    -> std::optional<SourceLocation> {
    std::optional<SourceLocation> found;
    semantic::forEachUsing(program, [&](const semantic::WrittenUsing& written) {
        if (!found && written.module.dotted() == module) {
            found = written.location;
        }
    });
    return found;
}

// Merge every project-local module this document reaches into its program,
// the way `kex -c`, `kex -R` and `kex -C` all do before checking. Without it
// the language server builds its checker from the prelude interface alone, so
// a record declared in a sibling module is an unknown name here: a union
// declared alongside it refuses its own members, and an annotation naming it
// goes unverified. Diagnostics then disagreed with every CLI mode.
//
// Unlike the compiler's own version, a dependency that does not parse is
// SKIPPED rather than fatal. A language server sees half-typed files
// constantly, including in the modules next door, and the right response is
// to check what it can.
//
// With `asWritten`, a module's `compiled do` blocks are read as the code in
// them (hir::readAsWritten) and not run.
auto mergeProjectModules(
    ast::Program& program,
    const std::string& documentPath,
    const std::vector<std::string>& moduleRoots,
    const semantic::ImportedInterfaces* interfaces,
    ProjectModules& retained,
    bool asWritten = false) -> void {
    module::Resolver resolver(moduleRoots);
    // Keyed by canonical path, so two spellings of one file are one file.
    auto identity = [](const std::string& path) {
        std::error_code error;
        auto resolved = std::filesystem::weakly_canonical(path, error);
        return error ? path : resolved.string();
    };
    // The document is already here. A module it uses that uses IT back —
    // `Rodolfo.Markup` naming `Rodolfo` from inside `rodolfo.kex` — would
    // otherwise merge a second copy of the document's own declarations, and
    // every function in it was then "defined twice for receiver".
    std::unordered_set<std::string> loaded{identity(documentPath)};
    std::vector<ast::Program*> pending;
    // For each retained module, the module name it was reached by and the place
    // in the document whose `using` reached it, directly or through others.
    std::vector<std::string> reachedAs;
    std::vector<std::optional<SourceLocation>> reachedFrom;

    auto discover = [&](const ast::Program& from, std::optional<SourceLocation> via) {
        auto names = module::collectUsingModules(from);
        semantic::Analyzer references(interfaces);
        (void)references.analyze(from);
        auto referenced = references.referencedModules();
        std::vector<std::string> ordered(referenced.begin(), referenced.end());
        // Sorted: `referencedModules` is a hash set, and letting the host's
        // hash order decide what gets merged makes diagnostics irreproducible.
        std::sort(ordered.begin(), ordered.end());
        for (const auto& name : ordered) {
            if (interfaces) {
                auto imported = interfaces->modules.find(name);
                if (imported != interfaces->modules.end() && imported->second.automaticImport) {
                    continue;
                }
            }
            names.push_back(name);
        }
        for (const auto& name : names) {
            auto resolved = resolver.resolve(name);
            if (!resolved) {
                continue;
            }
            if (!loaded.insert(identity(resolved->path)).second) {
                continue;
            }
            std::ifstream file(resolved->path, std::ios::binary);
            if (!file) {
                continue;
            }
            const std::string source(
                (std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            auto parsed = std::make_unique<ast::Program>();
            if (auto kept = asWritten
                                ? std::nullopt
                                : recallExpanded(resolved->path, source, moduleRoots, interfaces)) {
                *parsed = std::move(*kept);
            } else {
                const auto& path = keptPath(resolved->path);
                Lexer lexer(std::string(source), path);
                Parser parser(lexer.tokenizeAll(), path);
                *parsed = parser.parseProgram();
                if (!parser.diagnostics().empty()) {
                    continue;
                }
                // Expanded against its own path before it is merged, as the
                // compiler does (kexhq/kex#385): a sibling's `compiled do`
                // declarations are otherwise missing here, and every call to one
                // was "has no function" while the same file built. One that does
                // not expand is skipped, like one that does not parse.
                std::vector<semantic::Diagnostic> expansionDiagnostics;
                if (asWritten) {
                    module::shadowStandardLibraryModules(*parsed, path, moduleRoots);
                    hir::readAsWritten(*parsed);
                } else if (!expandAndKeep(
                               *parsed, path, source, true, moduleRoots, interfaces,
                               expansionDiagnostics)) {
                    continue;
                }
            }
            if (&from == &program) {
                via = usingLocationOf(program, name);
                if (!via && !program.items.empty()) {
                    via = std::visit(
                        [](const auto& node) -> std::optional<SourceLocation> {
                            if (node) {
                                return node->location;
                            }
                            return std::nullopt;
                        },
                        program.items.front());
                }
            }
            reachedAs.push_back(name);
            reachedFrom.push_back(via);
            pending.push_back(parsed.get());
            retained.paths.push_back(resolved->path);
            retained.programs.push_back(std::move(parsed));
        }
    };

    discover(program, std::nullopt);
    // Breadth-first: a module just merged can name modules of its own, and
    // discovery must not stop after one hop.
    for (size_t i = 0; i < pending.size(); ++i) {
        discover(*pending[i], reachedFrom[i]);
    }

    if (retained.programs.empty()) {
        return;
    }
    // A spec's base, merged already as a companion, is reached again when the
    // spec names its module: its `main` is the program's own (mergeDependencies).
    std::unordered_set<std::string> companions;
    for (const auto& file : program.companionFiles) {
        companions.insert(identity(file));
    }
    std::vector<ast::TopLevelItem> merged;
    for (size_t i = 0; i < retained.programs.size(); ++i) {
        auto& dependency = retained.programs[i];
        const bool companion = companions.contains(identity(retained.paths[i]));
        bool reported = false;
        for (auto& item : dependency->items) {
            if (companion) {
                if (ast::isMergedDeclaration(item)) {
                    merged.push_back(std::move(item));
                }
                continue;
            }
            // A program has one `main`, as the build says (mergeDependencies):
            // a used file's `main`, bare statement or top-level `using X do
            // ... end` body is reported, and not merged.
            const auto* main = std::get_if<std::unique_ptr<ast::MainBlock>>(&item);
            const bool isMain = main && *main && (*main)->isExplicitMain;
            if (const auto* at = isMain ? &(*main)->location : ast::topLevelStatementAt(item)) {
                if (!reported && reachedFrom[i]) {
                    auto diagnostic = semantic::makeDiagnostic(
                        semantic::Diagnostic::Level::Error,
                        isMain ? diag::Code::MainInDependency : diag::Code::StatementInDependency,
                        *reachedFrom[i], {{"module", reachedAs[i]}});
                    diagnostic.notes.push_back(
                        {*at,
                         isMain ? "its `main` is here" : "this statement runs at its top level"});
                    retained.diagnostics.push_back(std::move(diagnostic));
                    reported = true;
                }
            } else if (ast::isMergedDeclaration(item)) {
                merged.push_back(std::move(item));
            }
        }
    }
    for (auto& item : program.items) {
        merged.push_back(std::move(item));
    }
    program.items = std::move(merged);
}

// The search path for a document, in the order `tey` gives the compiler: the
// document's own `lib`/`src` first, then the enclosing tey package's `src`
// (a module nested under `src/tey/…` resolves against the package root's
// `src/`, which is the first root `tey build` itself passes), then anything
// the editor configured, then the locked dependencies of the enclosing tey
// package, then the standard library. Own-first is deliberate — a package
// that shadows a dependency's module name means its own
// (tey/src/tey/commands.kex, `sourceRoots`).
auto documentSearchPath(const std::string& filepath, const std::vector<std::string>& configured)
    -> std::vector<std::string> {
    namespace fs = std::filesystem;
    std::error_code ec;
    auto sourceDir = fs::weakly_canonical(filepath, ec).parent_path();
    if (ec) {
        sourceDir = fs::path(filepath).parent_path();
    }
    std::vector<std::string> roots;
    for (const auto* relative : {"lib", "src"}) {
        const auto candidate = sourceDir / relative;
        ec.clear();
        if (fs::is_directory(candidate, ec) && !ec) {
            roots.push_back(candidate.string());
        }
    }
    // The document's own directory only when it is itself the module root: a
    // file beside its modules (`src/foo.kex` next to `using Foo`) keeps
    // resolving. For anything deeper, the package roots below are the answer
    // and the directory itself would only shadow.
    const auto packageDirectory = teyPackageDirectory(filepath);
    if (roots.empty() && packageDirectory.empty()) {
        roots.push_back(sourceDir.string());
    }
    if (!packageDirectory.empty()) {
        for (const auto* relative : {"lib", "src"}) {
            const auto candidate = fs::path(packageDirectory) / relative;
            ec.clear();
            if (fs::is_directory(candidate, ec) && !ec) {
                appendRoot(roots, candidate.string());
            }
        }
        // A package that names its source folders keeps them at its top, and
        // its own directory is the root: `app/models/user.kex` is
        // `App.Models.User` (tey/src/tey/commands.kex, `sourceDirectoryAt`).
        if (teyPackageDeclaresSources(packageDirectory)) {
            appendRoot(roots, packageDirectory);
        }
    }
    if (roots.empty()) {
        roots.push_back(sourceDir.string());
    }
    for (const auto& root : configured) {
        appendRoot(roots, root);
    }
    for (auto& root : teyDependencyRoots(filepath)) {
        appendRoot(roots, std::move(root));
    }
    for (auto& root : standardLibraryModuleRoots()) {
        appendRoot(roots, std::move(root));
    }
    return roots;
}

// `initializationOptions: {"sourceRoots": ["..."]}` — extra module roots from
// the editor's own configuration. An escape hatch for the layouts no
// convention covers: a vendored tree, a monorepo sibling, a checkout that is
// not a tey package. Relative entries resolve against the first workspace
// folder, which is what an editor's project-local settings file means by one.
auto configuredSourceRoots(const ::lsp::InitializeParams& params) -> std::vector<std::string> {
    if (!params.initializationOptions) {
        return {};
    }
    const auto& options = *params.initializationOptions;
    if (!options.isObject()) {
        return {};
    }
    const auto* entries = options.object().find("sourceRoots");
    if (!entries || !entries->isArray()) {
        return {};
    }
    std::filesystem::path base;
    if (params.workspaceFolders && !params.workspaceFolders->isNull() &&
        !params.workspaceFolders->value().empty() &&
        params.workspaceFolders->value().front().uri.isFileUri()) {
        base = params.workspaceFolders->value().front().uri.fsPath();
    } else if (!params.rootUri.isNull() && params.rootUri->isFileUri()) {
        base = params.rootUri->fsPath();
    }
    std::vector<std::string> roots;
    for (const auto& entry : entries->array()) {
        if (!entry.isString() || entry.string().empty()) {
            continue;
        }
        std::filesystem::path root(entry.string());
        if (root.is_relative() && !base.empty()) {
            root = base / root;
        }
        std::error_code ec;
        // Silently dropped rather than reported: a stale entry in a shared
        // settings file should not turn into a diagnostic on every file.
        if (std::filesystem::is_directory(root, ec) && !ec) {
            roots.push_back(root.lexically_normal().string());
        }
    }
    return roots;
}

// A `package.kex` manifest is written in a vocabulary the stdlib describes
// but no program imports (`bundle`, `version`, `tey`, ...). Loading those
// declarations alongside it is what turns an editor's wall of "undefined
// function" into hover and completion — the same companion mechanism a
// `.spec.kex` uses for its base file.
auto manifestCompanion(const std::string& filepath) -> std::vector<std::string> {
    if (std::filesystem::path(filepath).filename() != "package.kex") {
        return {};
    }
    if (auto vocabulary = kex::manifestVocabularyFile(); !vocabulary.empty()) {
        return {vocabulary};
    }
    return {};
}

auto specCompanions(const std::string& filepath) -> std::vector<std::string> {
    constexpr std::string_view suffix = ".spec.kex";
    if (!std::string_view(filepath).ends_with(suffix)) {
        return manifestCompanion(filepath);
    }
    const auto stem = filepath.substr(0, filepath.size() - suffix.size());
    std::vector<std::string> candidates{stem + ".kex"};
    const auto directory = std::filesystem::path(stem).parent_path();
    if (directory.filename() == "spec") {
        candidates.push_back((directory.parent_path() / "examples" /
                              (std::filesystem::path(stem).filename().string() + ".kex"))
                                 .string());
    }
    for (const auto& candidate : candidates) {
        std::error_code error;
        if (std::filesystem::is_regular_file(candidate, error) && !error) {
            return {candidate};
        }
    }
    return {};
}

// The source file that compiles a `.ket` template — the one whose
// `Kex.embed("...")` names it, relative to that file's own directory — and
// the module it declares ("" when it declares none). A template is checked
// as part of that file: `params: [badge: Badge]` means the `Badge` declared
// beside the `Template.html(Kex.embed(...))`, and on its own it means
// nothing, so every field read through it was an undefined function.
//
// Only the template's own directory and its ancestors, up to the package,
// are searched: an embed path that climbs out with `..` is not found.
struct TemplateHost {
    std::string file;
    std::string module;
};

auto templateHost(const std::string& templatePath) -> std::optional<TemplateHost> {
    namespace fs = std::filesystem;
    const auto target = fs::path(templatePath).lexically_normal();
    const auto package = kex::lsp::teyPackageDirectory(templatePath);
    std::error_code ec;
    for (auto directory = target.parent_path(); !directory.empty();
         directory = directory.parent_path()) {
        const auto relative = target.lexically_relative(directory).generic_string();
        const auto needle = "Kex.embed(\"" + relative + "\")";
        std::vector<fs::path> sources;
        for (const auto& entry : fs::directory_iterator(directory, ec)) {
            if (entry.path().extension() == ".kex" && entry.is_regular_file(ec)) {
                sources.push_back(entry.path());
            }
        }
        // Sorted, so two files embedding the same template always resolve to
        // the same host whatever order the directory lists them in.
        std::sort(sources.begin(), sources.end());
        for (const auto& source : sources) {
            std::ifstream input(source, std::ios::binary);
            const std::string text(
                (std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
            if (text.find(needle) == std::string::npos) {
                continue;
            }
            TemplateHost host{source.string(), ""};
            // `module App.Views.Chat` heading the file, or the first
            // `module X do` in it.
            size_t lineStart = 0;
            while (lineStart < text.size()) {
                auto lineEnd = text.find('\n', lineStart);
                if (lineEnd == std::string::npos) {
                    lineEnd = text.size();
                }
                const auto line = std::string_view(text).substr(lineStart, lineEnd - lineStart);
                if (line.starts_with("module ")) {
                    auto name = line.substr(7);
                    name = name.substr(0, name.find_first_of(" \t\r"));
                    host.module = std::string(name);
                    break;
                }
                lineStart = lineEnd + 1;
            }
            return host;
        }
        // Outside any package, only the template's own directory.
        if (package.empty() || directory == fs::path(package).lexically_normal() ||
            !directory.has_relative_path()) {
            break;
        }
    }
    return std::nullopt;
}

auto utf16Column(const std::string& source, int line, int byteColumn) -> int {
    size_t offset = 0;
    for (int current = 1; current < line && offset < source.size(); ++current) {
        const auto newline = source.find('\n', offset);
        if (newline == std::string::npos) {
            return 0;
        }
        offset = newline + 1;
    }
    const auto byteLimit =
        std::min(source.size(), offset + static_cast<size_t>(std::max(0, byteColumn - 1)));
    int units = 0;
    while (offset < byteLimit) {
        const unsigned char lead = source[offset];
        size_t width = 1;
        if ((lead & 0xE0) == 0xC0) {
            width = 2;
        } else if ((lead & 0xF0) == 0xE0) {
            width = 3;
        } else if ((lead & 0xF8) == 0xF0) {
            width = 4;
        }
        if (offset + width > byteLimit) {
            width = 1;
        }
        units += width == 4 ? 2 : 1;
        offset += width;
    }
    return units;
}

auto byteOffsetForUtf16Column(
    const std::string& source, size_t lineStart, size_t lineEnd, unsigned int targetUnits)
    -> size_t {
    auto offset = lineStart;
    unsigned int units = 0;
    while (offset < lineEnd && units < targetUnits) {
        const unsigned char lead = source[offset];
        size_t width = 1;
        if ((lead & 0xE0) == 0xC0) {
            width = 2;
        } else if ((lead & 0xF0) == 0xE0) {
            width = 3;
        } else if ((lead & 0xF8) == 0xF0) {
            width = 4;
        }
        if (offset + width > lineEnd) {
            width = 1;
        }
        const unsigned int nextUnits = width == 4 ? 2 : 1;
        if (units + nextUnits > targetUnits) {
            break;
        }
        units += nextUnits;
        offset += width;
    }
    return offset;
}

auto protocolPosition(const SourceLocation& location, const std::string* source = nullptr)
    -> ::lsp::Position {
    return {
        .line = static_cast<unsigned int>(std::max(0, location.line - 1)),
        .character = static_cast<unsigned int>(
            source ? utf16Column(*source, location.line, location.column)
                   : std::max(0, location.column - 1)),
    };
}

// Forward-declared: the token length lives further down, next to the other
// source helpers.
auto identifierLengthAt(const std::string& source, const SourceLocation& location) -> unsigned int;

// Translates a SYNTHETIC location the analyzer reported for a `.ket`
// document's generated Kex (see `Document::ketOriginalText`) back into the
// original template's line/column, or nullopt when it falls in
// synthetic-only scaffolding (the generated function signature, the
// wrapping parens around an interpolation, `do`/`end`) with nothing in the
// template to point at (kexhq/kex#317). Identity for an ordinary `.kex`
// document (`ketOriginalText` empty).
auto translateKetLocation(const Document& document, SourceLocation location)
    -> std::optional<SourceLocation> {
    if (document.ketOriginalText.empty()) {
        return location;
    }
    // By line and column, which is where an ordinary `.kex` document shows
    // the diagnostic, rather than by `startOffset`: a checker diagnostic's
    // offset is often where its EXPRESSION starts, and for a `<%= %>` hole
    // that is the `(` wrapped around it, which no template byte is behind.
    // Every undefined function and type error in such a hole was dropped.
    auto synOffset = location.startOffset;
    if (location.line >= 1 && location.column >= 1) {
        size_t lineStart = 0;
        for (int line = 1; line < location.line && lineStart != std::string::npos; ++line) {
            lineStart = document.text.find('\n', lineStart);
            if (lineStart != std::string::npos) {
                ++lineStart;
            }
        }
        if (lineStart != std::string::npos) {
            synOffset = static_cast<int>(lineStart) + location.column - 1;
        }
    }
    if (synOffset < 0) {
        return std::nullopt;
    }
    const auto origOffset = kex::lsp::ket::mapOffset(document.ketSegments, synOffset);
    if (origOffset < 0) {
        return std::nullopt;
    }
    int line = 1, column = 1;
    for (int i = 0; i < origOffset && i < static_cast<int>(document.ketOriginalText.size()); i++) {
        if (document.ketOriginalText[i] == '\n') {
            line++;
            column = 1;
        } else {
            column++;
        }
    }
    location.line = line;
    location.column = column;
    return location;
}

// The reverse of `translateKetLocation`: an incoming request position, given
// by the client in the ORIGINAL `.ket` file's coordinates, translated to the
// SYNTHETIC coordinates `document.text` and the analyzer actually hold — so
// hover (and any future position-based request) can look the document up
// exactly as it does for an ordinary `.kex` file from here on. Returns
// nullopt when the position falls outside every hole (the template's own
// literal text, or its frontmatter): there is no Kex there to ask about.
// Identity for an ordinary `.kex` document.
auto translateKetPositionToSynthetic(const Document& document, ::lsp::Position original)
    -> std::optional<::lsp::Position> {
    if (document.ketOriginalText.empty()) {
        return original;
    }
    size_t lineStart = 0;
    for (unsigned int current = 0; current < original.line; ++current) {
        const auto newline = document.ketOriginalText.find('\n', lineStart);
        if (newline == std::string::npos) {
            return std::nullopt;
        }
        lineStart = newline + 1;
    }
    const auto newline = document.ketOriginalText.find('\n', lineStart);
    const auto lineEnd = newline == std::string::npos ? document.ketOriginalText.size() : newline;
    const auto origOffset =
        byteOffsetForUtf16Column(document.ketOriginalText, lineStart, lineEnd, original.character);
    int synOffset = -1;
    for (const auto& seg : document.ketSegments) {
        if (static_cast<int>(origOffset) >= seg.origStart &&
            static_cast<int>(origOffset) < seg.origEnd) {
            synOffset = seg.synStart + (static_cast<int>(origOffset) - seg.origStart);
            break;
        }
    }
    if (synOffset < 0) {
        return std::nullopt;
    }
    int line = 1, column = 1;
    for (int i = 0; i < synOffset && i < static_cast<int>(document.text.size()); i++) {
        if (document.text[i] == '\n') {
            line++;
            column = 1;
        } else {
            column++;
        }
    }
    return protocolPosition(SourceLocation{document.path, line, column}, &document.text);
}

// Where a diagnostic's squiggle ends when the checker reported only a start.
// One character was all it ever underlined, so an error about `parseValue`
// marked a single letter — usually the last one the eye lands on — and said
// nothing about which name it meant. An identifier is underlined whole.
auto pointEnd(const SourceLocation& location, const std::string* source = nullptr)
    -> ::lsp::Position {
    if (source) {
        if (const auto length = identifierLengthAt(*source, location); length > 1) {
            SourceLocation end = location;
            end.column += static_cast<int>(length);
            return protocolPosition(end, source);
        }
    }
    auto start = protocolPosition(location, source);
    ++start.character;
    return start;
}

auto completionPrefix(const std::string& source, unsigned int line, unsigned int character)
    -> std::string {
    size_t start = 0;
    for (unsigned int current = 0; current < line && start < source.size(); ++current) {
        const auto newline = source.find('\n', start);
        if (newline == std::string::npos) {
            return {};
        }
        start = newline + 1;
    }
    const auto lineEnd = source.find('\n', start);
    const auto end = lineEnd == std::string::npos ? source.size() : lineEnd;
    const auto cursor = byteOffsetForUtf16Column(source, start, end, character);
    auto begin = cursor;
    while (begin > start) {
        const unsigned char c = source[begin - 1];
        if (!std::isalnum(c) && c != '_' && c != '?' && c != '!') {
            break;
        }
        --begin;
    }
    if (begin > start && source[begin - 1] == '.') {
        auto receiver = begin - 1;
        if (receiver > start && source[receiver - 1] == ']') {
            int depth = 1;
            --receiver;
            while (receiver > start && depth > 0) {
                --receiver;
                if (source[receiver] == ']') {
                    ++depth;
                } else if (source[receiver] == '[') {
                    --depth;
                }
            }
        } else if (
            receiver > start && (source[receiver - 1] == '"' || source[receiver - 1] == '\'')) {
            const char quote = source[receiver - 1];
            --receiver;
            while (receiver > start) {
                --receiver;
                if (source[receiver] == quote &&
                    (receiver == start || source[receiver - 1] != '\\')) {
                    break;
                }
            }
        } else {
            while (receiver > start) {
                const unsigned char c = source[receiver - 1];
                if (!std::isalnum(c) && c != '_' && c != '.') {
                    break;
                }
                // A `.` beside another one is a range or a spread (`1..n`,
                // `[...items`), not a member access: the receiver starts after it.
                if (c == '.' && receiver - 1 > start && source[receiver - 2] == '.') {
                    break;
                }
                --receiver;
            }
        }
        begin = receiver;
    }
    return source.substr(begin, cursor - begin);
}

auto completionByteColumn(const std::string& source, unsigned int line, unsigned int character)
    -> uint32_t {
    size_t start = 0;
    for (unsigned int current = 0; current < line && start < source.size(); ++current) {
        const auto newline = source.find('\n', start);
        if (newline == std::string::npos) {
            return 1;
        }
        start = newline + 1;
    }
    const auto newline = source.find('\n', start);
    const auto end = newline == std::string::npos ? source.size() : newline;
    return static_cast<uint32_t>(
        byteOffsetForUtf16Column(source, start, end, character) - start + 1);
}

// If the cursor is naming the left-hand side of `with Capability = ...`,
// return the text already typed. The replacement expression after `=` is an
// ordinary expression and deliberately falls through to normal completion.
auto withTargetPrefix(const std::string& source, unsigned int line, unsigned int utf16Column)
    -> std::optional<std::string> {
    size_t lineStart = 0;
    for (unsigned int current = 0; current < line; ++current) {
        const auto newline = source.find('\n', lineStart);
        if (newline == std::string::npos) {
            return std::nullopt;
        }
        lineStart = newline + 1;
    }
    const auto lineEndPosition = source.find('\n', lineStart);
    const auto lineEnd = lineEndPosition == std::string::npos ? source.size() : lineEndPosition;
    const auto cursor = byteOffsetForUtf16Column(source, lineStart, lineEnd, utf16Column);
    auto beforeCursor = std::string_view(source).substr(lineStart, cursor - lineStart);
    const auto first = beforeCursor.find_first_not_of(" \t");
    if (first != std::string_view::npos) {
        beforeCursor.remove_prefix(first);
    }
    if (beforeCursor == "with") {
        return std::string{};
    }
    if (beforeCursor.rfind("with ", 0) != 0) {
        return std::nullopt;
    }
    auto target = beforeCursor.substr(5);
    while (!target.empty() && std::isspace(static_cast<unsigned char>(target.front()))) {
        target.remove_prefix(1);
    }
    if (target.find('=') != std::string_view::npos) {
        return std::nullopt;
    }
    return std::string(target);
}

// A `using` line up to the cursor: what is being written there.
struct WrittenUsingLine {
    enum class Part {
        Module, // `using KV86.Sc`
        Names,  // `using KV86.Screen, only: [te`
        Option, // `using KV86.Screen, on`
        Alias,  // `using KV86.Screen, as: S`: a name of the writer's own
    };
    Part part;
    std::string module;
    std::string typed;
    // The names already in the list.
    std::vector<std::string> written;
};

// Read from the text: a `using` being typed does not parse.
auto usingLineAt(const std::string& source, unsigned int line, unsigned int utf16Column)
    -> std::optional<WrittenUsingLine> {
    size_t lineStart = 0;
    for (unsigned int current = 0; current < line; ++current) {
        const auto newline = source.find('\n', lineStart);
        if (newline == std::string::npos) {
            return std::nullopt;
        }
        lineStart = newline + 1;
    }
    const auto lineEnd = std::min(source.find('\n', lineStart), source.size());
    const auto cursor = byteOffsetForUtf16Column(source, lineStart, lineEnd, utf16Column);
    const auto trimmed = [](std::string_view text) {
        const auto first = text.find_first_not_of(" \t");
        return first == std::string_view::npos ? std::string_view{} : text.substr(first);
    };
    auto rest = trimmed(std::string_view(source).substr(lineStart, cursor - lineStart));
    if (!rest.starts_with("using ") || rest.find('#') != std::string_view::npos) {
        return std::nullopt;
    }
    rest = trimmed(rest.substr(6));
    const auto pathEnd = rest.find_first_of(" \t,");
    WrittenUsingLine result{
        WrittenUsingLine::Part::Module, std::string(rest.substr(0, pathEnd)), {}, {}};
    if (pathEnd == std::string_view::npos) {
        return result;
    }
    const auto comma = rest.find(',', pathEnd);
    if (comma == std::string_view::npos) {
        return std::nullopt;
    }
    const auto options = rest.substr(comma + 1);
    const auto open = options.rfind('[');
    if (open != std::string_view::npos && options.find(']', open) == std::string_view::npos) {
        result.part = WrittenUsingLine::Part::Names;
        auto names = options.substr(open + 1);
        for (auto next = names.find(','); next != std::string_view::npos; next = names.find(',')) {
            result.written.emplace_back(trimmed(names.substr(0, next)));
            names.remove_prefix(next + 1);
        }
        result.typed = trimmed(names);
        return result;
    }
    const auto last = options.rfind(',');
    const auto option =
        trimmed(last == std::string_view::npos ? options : options.substr(last + 1));
    result.part = option.find(':') == std::string_view::npos ? WrittenUsingLine::Part::Option
                                                             : WrittenUsingLine::Part::Alias;
    result.typed = option;
    return result;
}

auto capabilityCompletions(
    const Workspace& db,
    const semantic::ImportedInterfaces& interfaces,
    const std::string& path,
    std::string_view prefix) -> ::lsp::Array<::lsp::CompletionItem> {
    ::lsp::Array<::lsp::CompletionItem> result;
    std::unordered_set<std::string> added;
    auto add = [&](const std::string& name) {
        if (name.rfind(prefix, 0) != 0 || !added.insert(name).second) {
            return;
        }
        result.push_back({
            .label = name,
            .kind = ::lsp::CompletionItemKind::Struct,
            .detail = "capability " + name,
            .filterText = name,
            .insertText = name,
        });
    };
    for (const auto& symbol : db.symbolsFor(path)) {
        if (symbol.kind == semantic::SymbolKind::Module && symbol.isCapability) {
            add(symbol.module.empty() ? symbol.name : symbol.module + "." + symbol.name);
        }
    }
    for (const auto& [name, interface] : interfaces.modules) {
        if (interface.isCapability) {
            add(name);
        }
    }
    return result;
}

auto sourceLocalReceiverQualifier(
    const std::string& source, std::string_view receiver, size_t beforeOffset) -> std::string {
    const auto needle = "let " + std::string(receiver);
    auto found = source.rfind(needle, beforeOffset);
    while (found != std::string::npos) {
        const bool boundary = found == 0 || source[found - 1] == ' ' || source[found - 1] == '\t' ||
                              source[found - 1] == '\n';
        const auto afterName = found + needle.size();
        const bool nameBoundary = afterName >= source.size() ||
                                  !std::isalnum(static_cast<unsigned char>(source[afterName]));
        if (boundary && nameBoundary) {
            auto cursor = afterName;
            while (cursor < source.size() && (source[cursor] == ' ' || source[cursor] == '\t')) {
                ++cursor;
            }
            if (cursor < source.size() && source[cursor] == ':') {
                ++cursor;
                while (cursor < source.size() &&
                       std::isspace(static_cast<unsigned char>(source[cursor]))) {
                    ++cursor;
                }
                auto end = cursor;
                while (end < source.size() &&
                       (std::isalnum(static_cast<unsigned char>(source[end])) ||
                        source[end] == '_' || source[end] == '.')) {
                    ++end;
                }
                if (end > cursor) {
                    return source.substr(cursor, end - cursor);
                }
            }
            const auto equals = source.find('=', cursor);
            const auto lineEnd = source.find('\n', cursor);
            if (equals != std::string::npos && (lineEnd == std::string::npos || equals < lineEnd)) {
                cursor = equals + 1;
                while (cursor < source.size() &&
                       std::isspace(static_cast<unsigned char>(source[cursor]))) {
                    ++cursor;
                }
                if (cursor < source.size()) {
                    if (source[cursor] == '[') {
                        return "List";
                    }
                    if (source[cursor] == '{') {
                        return "Map";
                    }
                    if (source[cursor] == '"') {
                        return "String";
                    }
                    if (source[cursor] == '\'') {
                        return "Char";
                    }
                    if (std::isdigit(static_cast<unsigned char>(source[cursor]))) {
                        return "Integer";
                    }
                    if (kex::startsUppercase(std::string_view(source).substr(cursor))) {
                        auto end = cursor + 1;
                        while (end < source.size() &&
                               (std::isalnum(static_cast<unsigned char>(source[end])) ||
                                source[end] == '_' || source[end] == '.')) {
                            ++end;
                        }
                        return source.substr(cursor, end - cursor);
                    }
                }
            }
            return {};
        }
        if (!found) {
            break;
        }
        found = source.rfind(needle, found - 1);
    }
    return {};
}

auto sourceLocalDefinition(
    const std::string& source, const std::string& path, std::string_view name, size_t beforeOffset)
    -> std::optional<SourceLocation> {
    if (name.empty() || source.empty()) {
        return std::nullopt;
    }
    auto identifier = [](unsigned char c) {
        return std::isalnum(c) || c == '_' || c == '?' || c == '!';
    };
    auto found = source.rfind(name, std::min(beforeOffset, source.size() - 1));
    while (found != std::string::npos) {
        const auto end = found + name.size();
        const bool boundaries =
            (found == 0 || !identifier(static_cast<unsigned char>(source[found - 1]))) &&
            (end >= source.size() || !identifier(static_cast<unsigned char>(source[end])));
        if (boundaries) {
            const auto lineStartPosition = source.rfind('\n', found);
            const auto lineStart =
                lineStartPosition == std::string::npos ? 0 : lineStartPosition + 1;
            auto prefixEnd = found;
            while (prefixEnd > lineStart &&
                   std::isspace(static_cast<unsigned char>(source[prefixEnd - 1]))) {
                --prefixEnd;
            }
            auto prefixStart = prefixEnd;
            while (prefixStart > lineStart &&
                   identifier(static_cast<unsigned char>(source[prefixStart - 1]))) {
                --prefixStart;
            }
            const auto declarationKeyword =
                std::string_view(source).substr(prefixStart, prefixEnd - prefixStart);

            auto suffix = end;
            while (suffix < source.size() && (source[suffix] == ' ' || source[suffix] == '\t')) {
                ++suffix;
            }
            const auto lineEndPosition = source.find('\n', found);
            const auto lineEnd =
                lineEndPosition == std::string::npos ? source.size() : lineEndPosition;
            const auto line = std::string_view(source).substr(lineStart, lineEnd - lineStart);
            const auto relative = found - lineStart;
            const auto declaration = line.find("let ");
            const auto mutation = line.find("var ");
            const auto equals = line.find('=', relative + name.size());
            const auto arrow = line.find("->", relative + name.size());
            const auto openBar = line.rfind('|', relative);
            const auto closeBar = line.find('|', relative + name.size());
            const auto openParen = line.rfind('(', relative);
            const auto closeParen = line.find(')', relative + name.size());
            const bool simpleBinding = declarationKeyword == "let" || declarationKeyword == "var";
            const bool destructuredBinding =
                ((declaration != std::string_view::npos && declaration < relative) ||
                 (mutation != std::string_view::npos && mutation < relative)) &&
                equals != std::string_view::npos;
            const bool clauseBinding = arrow != std::string_view::npos;
            const bool blockParameter = openBar != std::string_view::npos &&
                                        closeBar != std::string_view::npos && openBar < relative;
            const bool functionParameter =
                declaration != std::string_view::npos && declaration < relative &&
                openParen != std::string_view::npos && openParen < relative &&
                closeParen != std::string_view::npos;
            if (simpleBinding || destructuredBinding || clauseBinding || blockParameter ||
                functionParameter) {
                int line = 1;
                for (size_t cursor = 0; cursor < found; ++cursor) {
                    if (source[cursor] == '\n') {
                        ++line;
                    }
                }
                return SourceLocation{path, line, static_cast<int>(found - lineStart + 1)};
            }
        }
        if (!found) {
            break;
        }
        found = source.rfind(name, found - 1);
    }
    return std::nullopt;
}

// Byte offset of a 1-based line/column, and the inverse. Both appear inline in
// several places already; these are for callers that need to walk the source
// from a node's position and then report what they found.
auto offsetOfLocation(const std::string& source, const SourceLocation& location) -> size_t {
    if (location.line < 1 || location.column < 1) {
        return std::string::npos;
    }
    size_t offset = 0;
    for (int line = 1; line < location.line; ++line) {
        const auto newline = source.find('\n', offset);
        if (newline == std::string::npos) {
            return std::string::npos;
        }
        offset = newline + 1;
    }
    offset += static_cast<size_t>(location.column - 1);
    return offset > source.size() ? std::string::npos : offset;
}

auto locationOfOffset(const std::string& source, size_t offset)
    -> std::pair<unsigned int, unsigned int> {
    unsigned int line = 1;
    size_t lineStart = 0;
    for (size_t i = 0; i < offset && i < source.size(); ++i) {
        if (source[i] == '\n') {
            ++line;
            lineStart = i + 1;
        }
    }
    return {line, static_cast<unsigned int>(offset - lineStart) + 1};
}

// Builds the `::lsp::Location` a go-to-definition answer points at, given
// where the definition lives (`location`, `nameLength` bytes long) and
// `source`, the already-resolved text for `location.file` (nullptr when
// unavailable). When that file IS the currently open `.ket` document,
// translates the range back through its hole map first — a `params:`
// name's own declaration is exactly this case — since `location` is in the
// SYNTHETIC coordinates the analyzer indexed, not the template's own
// (kexhq/kex#317). A definition in any OTHER file needs no translation:
// that file's coordinates are already real. Returns nullopt only when a
// `.ket` location fails to map back (should not happen for a location the
// analyzer itself reported, but a request answered "no definition" is
// always safer than one pointing at the wrong place).
auto definitionLocation(
    const Document& document, SourceLocation location, size_t nameLength, const std::string* source)
    -> std::optional<::lsp::Location>;

// `location` moved onto `name` when it points at the keyword before it: a
// function is recorded at its `let`/`foul` in some declaration shapes, so a
// definition range of the name's length covered `let ` instead of the name.
// Where the record declared at `record` declares `field` (`  name : Type`):
// the field's own line, up to the record's `end`.
auto fieldDeclaration(const std::string& source, SourceLocation record, const std::string& field)
    -> std::optional<SourceLocation> {
    if (record.line < 1) {
        return std::nullopt;
    }
    size_t lineStart = 0;
    for (int line = 1; line < record.line; ++line) {
        const auto newline = source.find('\n', lineStart);
        if (newline == std::string::npos) {
            return std::nullopt;
        }
        lineStart = newline + 1;
    }
    // Past the `record` line itself.
    if (const auto newline = source.find('\n', lineStart); newline != std::string::npos) {
        lineStart = newline + 1;
    } else {
        return std::nullopt;
    }
    for (int line = record.line + 1; lineStart < source.size(); ++line) {
        const auto newline = source.find('\n', lineStart);
        const auto end = newline == std::string::npos ? source.size() : newline;
        auto text = std::string_view(source).substr(lineStart, end - lineStart);
        const auto indent = text.find_first_not_of(" \t");
        if (indent != std::string_view::npos) {
            const auto rest = text.substr(indent);
            if (rest == "end" || rest.starts_with("end ")) {
                return std::nullopt;
            }
            if (rest.starts_with(field)) {
                const auto after = rest.substr(field.size()).find_first_not_of(" \t");
                if (after != std::string_view::npos && rest[field.size() + after] == ':') {
                    return SourceLocation{record.file, line, static_cast<int>(indent) + 1};
                }
            }
        }
        if (newline == std::string::npos) {
            break;
        }
        lineStart = newline + 1;
    }
    return std::nullopt;
}

auto atDeclaredName(const std::string& source, SourceLocation location, const std::string& name)
    -> SourceLocation {
    if (location.line < 1 || location.column < 1 || name.empty()) {
        return location;
    }
    size_t offset = 0;
    for (int line = 1; line < location.line; ++line) {
        const auto newline = source.find('\n', offset);
        if (newline == std::string::npos) {
            return location;
        }
        offset = newline + 1;
    }
    const auto start = offset + static_cast<size_t>(location.column - 1);
    if (source.compare(start, name.size(), name) == 0) {
        return location;
    }
    for (const std::string keyword : {"let ", "foul ", "slot ", "foul slot "}) {
        if (source.compare(start, keyword.size(), keyword) == 0 &&
            source.compare(start + keyword.size(), name.size(), name) == 0) {
            location.column += static_cast<int>(keyword.size());
            return location;
        }
    }
    return location;
}

auto definitionLocation(
    const Document& document, SourceLocation location, size_t nameLength, const std::string* source)
    -> std::optional<::lsp::Location> {
    auto endLocation = location;
    endLocation.column += static_cast<int>(nameLength);
    if (location.file == document.path && !document.ketOriginalText.empty()) {
        location.startOffset = static_cast<int>(offsetOfLocation(document.text, location));
        endLocation.startOffset = location.startOffset + static_cast<int>(nameLength);
        const auto translatedStart = translateKetLocation(document, location);
        const auto translatedEnd = translateKetLocation(document, endLocation);
        if (!translatedStart || !translatedEnd) {
            return std::nullopt;
        }
        return ::lsp::Location{
            .uri = ::lsp::Uri::fileUriFromPath(document.path),
            .range =
                {
                    .start = protocolPosition(*translatedStart, &document.ketOriginalText),
                    .end = protocolPosition(*translatedEnd, &document.ketOriginalText),
                },
        };
    }
    return ::lsp::Location{
        .uri = ::lsp::Uri::fileUriFromPath(location.file),
        .range =
            {
                .start = protocolPosition(location, source),
                .end = protocolPosition(endLocation, source),
            },
    };
}

auto identifierLengthAt(const std::string& source, const SourceLocation& location) -> unsigned int {
    if (location.line < 1 || location.column < 1) {
        return 0;
    }
    size_t offset = 0;
    for (int line = 1; line < location.line; ++line) {
        const auto newline = source.find('\n', offset);
        if (newline == std::string::npos) {
            return 0;
        }
        offset = newline + 1;
    }
    offset += static_cast<size_t>(location.column - 1);
    if (offset >= source.size()) {
        return 0;
    }
    auto isIdentifier = [](unsigned char c) {
        return std::isalnum(c) || c == '_' || c == '?' || c == '!';
    };
    // `!` and `?` end a name (`save!`, `empty?`) but never start one: at the
    // `!` of `!control.hint` this is the negation, not a name, and claiming
    // `!control` for it hid `control`'s own hover (kexhq/kex#456).
    const auto first = static_cast<unsigned char>(source[offset]);
    if (!std::isalnum(first) && first != '_') {
        return 0;
    }
    const auto start = offset;
    while (offset < source.size() && isIdentifier(static_cast<unsigned char>(source[offset]))) {
        ++offset;
    }
    return static_cast<unsigned int>(offset - start);
}

auto callNameLocation(
    const std::string& source, const ast::Expr& expression, const std::string& name, bool function)
    -> std::optional<SourceLocation> {
    if (expression.location.line < 1 || name.empty()) {
        return std::nullopt;
    }
    // A dot call knows where its name is written: two calls of one name on
    // one line (`xs.tie { |x| ys.tie { ... } }`) are told apart by it.
    if (const auto* call = std::get_if<ast::DotCall>(&expression.kind);
        function && call && call->name == name && call->nameLocation.line > 0) {
        return call->nameLocation;
    }
    size_t lineStart = 0;
    for (int line = 1; line < expression.location.line; ++line) {
        const auto newline = source.find('\n', lineStart);
        if (newline == std::string::npos) {
            return std::nullopt;
        }
        lineStart = newline + 1;
    }
    const auto newline = source.find('\n', lineStart);
    const auto lineEnd = newline == std::string::npos ? source.size() : newline;
    // Dot call locations may cover the whole receiver chain rather than
    // the final member token. Search the complete source line and use the
    // member boundary below to locate the actual hovered name.
    auto cursor = lineStart;
    auto identifier = [](unsigned char c) {
        return std::isalnum(c) || c == '_' || c == '?' || c == '!';
    };
    while ((cursor = source.find(name, cursor)) != std::string::npos && cursor < lineEnd) {
        const bool leftBoundary =
            cursor == lineStart || !identifier(static_cast<unsigned char>(source[cursor - 1]));
        const bool rightBoundary =
            cursor + name.size() >= lineEnd ||
            !identifier(static_cast<unsigned char>(source[cursor + name.size()]));
        const bool functionBoundary =
            !function || (cursor > lineStart && source[cursor - 1] == '.');
        if (leftBoundary && rightBoundary && functionBoundary) {
            return SourceLocation{
                expression.location.file, expression.location.line,
                static_cast<int>(cursor - lineStart + 1)};
        }
        cursor += name.size();
    }
    return std::nullopt;
}

struct WordAtPosition {
    uint32_t byteColumn = 1;
    uint32_t byteLength = 0;
    std::string text;
};

auto wordAt(const std::string& source, unsigned int line, unsigned int character)
    -> WordAtPosition {
    size_t lineStart = 0;
    for (unsigned int current = 0; current < line && lineStart < source.size(); ++current) {
        const auto newline = source.find('\n', lineStart);
        if (newline == std::string::npos) {
            return {};
        }
        lineStart = newline + 1;
    }
    const auto newline = source.find('\n', lineStart);
    const auto lineEnd = newline == std::string::npos ? source.size() : newline;
    auto cursor = byteOffsetForUtf16Column(source, lineStart, lineEnd, character);
    auto isIdentifier = [](unsigned char c) {
        return std::isalnum(c) || c == '_' || c == '?' || c == '!';
    };
    if (cursor == lineEnd ||
        (cursor < lineEnd && !isIdentifier(static_cast<unsigned char>(source[cursor])))) {
        if (cursor == lineStart || !isIdentifier(static_cast<unsigned char>(source[cursor - 1]))) {
            return {};
        }
        --cursor;
    }
    auto start = cursor;
    auto end = cursor + 1;
    while (start > lineStart && isIdentifier(static_cast<unsigned char>(source[start - 1]))) {
        --start;
    }
    while (end < lineEnd && isIdentifier(static_cast<unsigned char>(source[end]))) {
        ++end;
    }
    // Only a name's END may be `!` or `?`: in `!control.hint` the word is
    // `control`, after the negation (kexhq/kex#456).
    while (start < end && (source[start] == '!' || source[start] == '?')) {
        ++start;
    }
    if (start == end) {
        return {};
    }
    return {
        .byteColumn = static_cast<uint32_t>(start - lineStart + 1),
        .byteLength = static_cast<uint32_t>(end - start),
        .text = source.substr(start, end - start),
    };
}

auto moduleQualifierBeforeWord(const std::string& source, unsigned int line, uint32_t byteColumn)
    -> std::string {
    size_t lineStart = 0;
    for (unsigned int current = 0; current < line && lineStart < source.size(); ++current) {
        const auto newline = source.find('\n', lineStart);
        if (newline == std::string::npos) {
            return {};
        }
        lineStart = newline + 1;
    }
    const auto wordStart = lineStart + byteColumn - 1;
    if (wordStart <= lineStart || source[wordStart - 1] != '.') {
        return {};
    }
    auto begin = wordStart - 1;
    while (begin > lineStart) {
        const unsigned char c = source[begin - 1];
        if (!std::isalnum(c) && c != '_' && c != '.') {
            break;
        }
        --begin;
    }
    auto qualifier = source.substr(begin, wordStart - begin - 1);
    if (qualifier.empty() || !kex::startsUppercase(qualifier)) {
        return {};
    }
    return qualifier;
}

auto isTypeAnnotationPosition(const std::string& source, unsigned int line, uint32_t byteColumn)
    -> bool {
    size_t lineStart = 0;
    for (unsigned int current = 0; current < line && lineStart < source.size(); ++current) {
        const auto newline = source.find('\n', lineStart);
        if (newline == std::string::npos) {
            return false;
        }
        lineStart = newline + 1;
    }
    const auto wordStart = lineStart + static_cast<size_t>(byteColumn - 1);
    if (wordStart > source.size()) {
        return false;
    }
    auto prefix = std::string_view(source).substr(lineStart, wordStart - lineStart);

    // Parameter, binding, and record-field annotations all introduce their
    // type with ':'. Function results use '->'. Nested generic/list syntax
    // may occur between that marker and the hovered name, so looking at the
    // whole line prefix is intentional.
    const auto colon = prefix.rfind(':');
    const auto arrow = prefix.rfind("->");
    const auto assignment = prefix.rfind('=');
    const auto marker = std::max(
        colon == std::string_view::npos ? 0 : colon + 1,
        arrow == std::string_view::npos ? 0 : arrow + 2);
    return marker > 0 && (assignment == std::string_view::npos || assignment < marker);
}

auto isNamespaceReceiverPosition(
    const std::string& source, unsigned int line, uint32_t byteColumn, uint32_t byteLength)
    -> bool {
    size_t lineStart = 0;
    for (unsigned int current = 0; current < line && lineStart < source.size(); ++current) {
        const auto newline = source.find('\n', lineStart);
        if (newline == std::string::npos) {
            return false;
        }
        lineStart = newline + 1;
    }
    auto offset = lineStart + static_cast<size_t>(byteColumn - 1 + byteLength);
    while (offset < source.size() && (source[offset] == ' ' || source[offset] == '\t')) {
        ++offset;
    }
    return offset < source.size() && source[offset] == '.';
}

// Whether the cursor sits in a bare atom literal: a `:` directly followed by
// a lowercase-led name, whose `@`s continue it (`:b@localhost`) — the lexer's
// own rule (Lexer::lexAtom), so the answer matches how the code will parse.
// `::>` and `name :> Type` are annotations, never atoms.
// Whether a diagnostic's file is the document being published. An empty
// file is the document's own; any other spelling of the same path (relative,
// through a symlink) still counts, so no real error of this file is dropped.
auto belongsToDocument(std::string_view file, std::string_view document) -> bool {
    if (file.empty() || file == document) {
        return true;
    }
    std::error_code error;
    return std::filesystem::equivalent(
               std::filesystem::path(file), std::filesystem::path(document), error) &&
           !error;
}

auto insideAtomLiteral(const std::string& text, unsigned int line, unsigned int character) -> bool {
    size_t lineStart = 0;
    for (unsigned int current = 0; current < line; ++current) {
        const auto newline = text.find('\n', lineStart);
        if (newline == std::string::npos) {
            return false;
        }
        lineStart = newline + 1;
    }
    const auto lineEndPosition = text.find('\n', lineStart);
    const auto lineEnd = lineEndPosition == std::string::npos ? text.size() : lineEndPosition;
    const auto cursor = byteOffsetForUtf16Column(text, lineStart, lineEnd, character);
    auto start = cursor;
    while (start > lineStart && (std::isalnum(static_cast<unsigned char>(text[start - 1])) ||
                                 text[start - 1] == '_' || text[start - 1] == '@')) {
        --start;
    }
    if (start == cursor || start == lineStart || text[start - 1] != ':') {
        return false;
    }
    if (start - 1 > lineStart && text[start - 2] == ':') {
        return false;
    }
    return std::islower(static_cast<unsigned char>(text[start]));
}

auto atFieldType(
    const std::string& source,
    unsigned int line,
    uint32_t byteColumn,
    std::string_view field,
    const Workspace& db,
    const std::string& file) -> std::string {
    size_t lineStart = 0;
    for (unsigned int current = 0; current < line; ++current) {
        const auto newline = source.find('\n', lineStart);
        if (newline == std::string::npos) {
            return {};
        }
        lineStart = newline + 1;
    }
    const auto offset = lineStart + static_cast<size_t>(byteColumn - 1);
    if (offset == 0 || offset > source.size() || source[offset - 1] != '@') {
        return {};
    }
    auto make = source.rfind("make ", offset);
    if (make == std::string::npos) {
        return {};
    }
    auto targetStart = make + 5;
    while (targetStart < source.size() &&
           std::isspace(static_cast<unsigned char>(source[targetStart]))) {
        ++targetStart;
    }
    auto targetEnd = targetStart;
    while (targetEnd < source.size() &&
           (std::isalnum(static_cast<unsigned char>(source[targetEnd])) ||
            source[targetEnd] == '_' || source[targetEnd] == '.')) {
        ++targetEnd;
    }
    if (targetEnd == targetStart) {
        return {};
    }
    const auto* record = db.findSymbol(source.substr(targetStart, targetEnd - targetStart), file);
    if (!record || record->kind != semantic::SymbolKind::Record) {
        return {};
    }
    const auto marker = "\n  " + std::string(field) + " : ";
    const auto fieldStart = record->detail.find(marker);
    if (fieldStart == std::string::npos) {
        return {};
    }
    const auto typeStart = fieldStart + marker.size();
    const auto typeEnd = record->detail.find('\n', typeStart);
    return record->detail.substr(
        typeStart, typeEnd == std::string::npos ? std::string::npos : typeEnd - typeStart);
}

auto documentationBeforeSource(std::string_view source, const SourceLocation& definition)
    -> std::string {
    if (definition.line <= 1) {
        return {};
    }
    std::vector<std::string_view> lines;
    size_t start = 0;
    while (start <= source.size()) {
        const auto end = source.find('\n', start);
        lines.push_back(source.substr(
            start, end == std::string_view::npos ? source.size() - start : end - start));
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }
    auto index = static_cast<size_t>(definition.line - 1);
    if (index > lines.size()) {
        index = lines.size();
    }
    std::vector<std::string> docs;
    while (index > 0) {
        auto line = lines[--index];
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string_view::npos || line[first] != '#') {
            break;
        }
        line.remove_prefix(first + 1);
        if (!line.empty() && line.front() == ' ') {
            line.remove_prefix(1);
        }
        // A section banner separates groups of declarations for a reader; it
        // documents none of them. Collected as documentation it became the
        // first line of a hover — the type `Integer` answered with a rule and
        // a paragraph about durations, because period.kex's `make Integer do`
        // sits under one. A banner ends the walk rather than joining it.
        const auto isBanner = [](std::string_view text) {
            size_t rule = 0;
            for (size_t i = 0; i < text.size(); ++i) {
                // The box-drawing dash is three bytes in UTF-8; count its lead
                // byte only, so a run of them outweighs the title beside it.
                if (static_cast<unsigned char>(text[i]) == 0xE2) {
                    ++rule;
                    i += 2;
                } else if (text[i] == '-' || text[i] == '=' || text[i] == '_') {
                    ++rule;
                }
            }
            return rule >= 8;
        };
        if (isBanner(line)) {
            break;
        }
        docs.emplace_back(line);
    }
    std::reverse(docs.begin(), docs.end());
    std::string result;
    for (const auto& line : docs) {
        if (!result.empty()) {
            result += '\n';
        }
        result += line;
    }
    return result;
}

auto documentationBefore(const FileState& state, const SourceLocation& definition) -> std::string {
    return documentationBeforeSource(state.source, definition);
}

// `call`, when the documentation is that of the function a call selected, says
// the types there: `Item?`, where the documentation has the declaration's `X?`.
auto renderRdoc(std::string documentation, const Document::HoverEntry* call = nullptr)
    -> std::string {
    auto inlineCode = [](std::string line) {
        size_t cursor = 0;
        while ((cursor = line.find('+', cursor)) != std::string::npos) {
            const auto end = line.find('+', cursor + 1);
            if (end == std::string::npos) {
                break;
            }
            if (end == cursor + 1) {
                cursor = end + 1;
                continue;
            }
            line[cursor] = '`';
            line[end] = '`';
            cursor = end + 1;
        }
        return line;
    };

    std::istringstream input(documentation);
    std::string output;
    std::string line;
    bool example = false;
    bool fenced = false;
    auto appendLine = [&](const std::string& value = std::string{}) {
        if (!output.empty()) {
            output += '\n';
        }
        output += value;
    };
    auto closeExample = [&]() {
        if (!example) {
            return;
        }
        if (fenced) {
            appendLine("```");
        }
        example = false;
        fenced = false;
    };
    while (std::getline(input, line)) {
        if (line.rfind("@example", 0) == 0) {
            closeExample();
            // What follows the tag on its line is the example's title.
            const auto title = line.find_first_not_of(" \t", std::string("@example").size());
            appendLine(
                title == std::string::npos ? "**Example:**"
                                           : "**Example:** " + inlineCode(line.substr(title)));
            example = true;
            continue;
        }
        if (line.rfind("@param ", 0) == 0 || line.rfind("@return", 0) == 0) {
            closeExample();
            const bool parameter = line.rfind("@param ", 0) == 0;
            auto rest = line.substr(parameter ? 7 : 7);
            std::string name;
            if (parameter) {
                const auto separator = rest.find_first_of(" \t");
                name = rest.substr(0, separator);
                rest = separator == std::string::npos ? std::string{} : rest.substr(separator + 1);
            }
            std::string description;
            auto type = help::tagType(rest, description);
            rest = std::move(description);
            if (call && !type.empty()) {
                std::string called;
                if (!parameter) {
                    called = call->resultType;
                } else if (const auto given = call->parameterTypes.find(name);
                           given != call->parameterTypes.end()) {
                    called = given->second;
                }
                if (!called.empty()) {
                    type = std::move(called);
                }
            }
            std::string rendered = parameter ? "**Parameter `" + name + "`:**" : "**Returns:**";
            if (!type.empty()) {
                rendered += " `" + type + "`";
            }
            if (!rest.empty()) {
                rendered += " " + inlineCode(rest);
            }
            appendLine(rendered);
            continue;
        }
        if (example) {
            if (line.empty()) {
                if (fenced) {
                    closeExample();
                }
                appendLine();
            } else {
                if (!fenced) {
                    appendLine();
                    appendLine("```kex");
                    fenced = true;
                }
                if (line.rfind("  ", 0) == 0) {
                    line.erase(0, 2);
                }
                appendLine(line);
            }
            continue;
        }
        appendLine(inlineCode(line));
    }
    closeExample();
    return output;
}

auto documentedDeclarationName(std::string_view line) -> std::string {
    const auto first = line.find_first_not_of(" \t");
    if (first == std::string_view::npos) {
        return {};
    }
    line.remove_prefix(first);
    if (line.rfind("foul ", 0) == 0) {
        line.remove_prefix(5);
    }
    if (line.rfind("public ", 0) == 0) {
        line.remove_prefix(7);
    }
    if (line.rfind("private ", 0) == 0) {
        line.remove_prefix(8);
    }
    for (const auto keyword : {"module ", "record ", "type ", "trait ", "make "}) {
        if (line.rfind(keyword, 0) != 0) {
            continue;
        }
        line.remove_prefix(std::char_traits<char>::length(keyword));
        const auto end = line.find_first_of(" <(=,\t");
        return std::string(line.substr(0, end));
    }
    if (line.rfind("let ", 0) == 0) {
        line.remove_prefix(4);
    } else if (line.rfind("var ", 0) == 0) {
        line.remove_prefix(4);
    } else {
        const auto annotation = line.find(" :");
        if (annotation == std::string_view::npos) {
            return {};
        }
        line = line.substr(0, annotation);
    }
    const auto end = line.find_first_of("( =\t");
    auto name = line.substr(0, end);
    if (name.empty()) {
        return {};
    }
    if (!std::isalnum(static_cast<unsigned char>(name.front())) && name.front() != '_') {
        return {};
    }
    return std::string(name);
}

// A comment that is mostly rule characters: `# ── Durations ─────────`. The
// box-drawing dash is three bytes in UTF-8, so only its lead byte is counted —
// a run of them then outweighs the title sitting beside it.
auto isDocumentationBanner(std::string_view text) -> bool {
    size_t rule = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        if (static_cast<unsigned char>(text[i]) == 0xE2) {
            ++rule;
            i += 2;
        } else if (text[i] == '-' || text[i] == '=' || text[i] == '_') {
            ++rule;
        }
    }
    return rule >= 8;
}

auto sourceDocumentation(const std::string& source)
    -> std::unordered_map<std::string, std::vector<std::string>> {
    std::unordered_map<std::string, std::vector<std::string>> result;
    std::istringstream input(source);
    std::vector<std::string> pending;
    std::string line;
    while (std::getline(input, line)) {
        const auto first = line.find_first_not_of(" \t");
        if (first != std::string::npos && line[first] == '#') {
            auto comment = line.substr(first + 1);
            if (!comment.empty() && comment.front() == ' ') {
                comment.erase(0, 1);
            }
            // A section banner documents nothing — it separates groups of
            // declarations for a reader. Kept, it became the opening line of a
            // hover: the type `Integer` answered with a rule and a paragraph
            // about durations, because period.kex's `make Integer do` sits under
            // one. Anything gathered above it belongs to the previous section.
            if (isDocumentationBanner(comment)) {
                pending.clear();
                continue;
            }
            pending.push_back(std::move(comment));
            continue;
        }
        if (first == std::string::npos) {
            if (!pending.empty()) {
                pending.emplace_back();
            }
            continue;
        }
        const auto name = documentedDeclarationName(line);
        if (!name.empty() && !pending.empty()) {
            while (!pending.empty() && pending.back().empty()) {
                pending.pop_back();
            }
            std::string docs;
            for (const auto& comment : pending) {
                if (!docs.empty()) {
                    docs += '\n';
                }
                docs += comment;
            }
            auto& entries = result[name];
            if (!docs.empty() && std::find(entries.begin(), entries.end(), docs) == entries.end()) {
                entries.push_back(std::move(docs));
            }
        }
        pending.clear();
    }
    return result;
}

auto qualifiedSourceDocumentation(const std::string& source, const std::string& path)
    -> std::unordered_map<std::string, std::vector<std::string>> {
    std::unordered_map<std::string, std::vector<std::string>> result;
    Lexer lexer(source, path);
    Parser parser(lexer.tokenizeAll(), path);
    auto program = parser.parseProgram();
    // Where a function's signature line (`reduce :> …`) is documented, that is
    // its documentation: a comment above its `let` is a note on how it is
    // written (list.kex's on `reduce` recursing when compiled), and was shown
    // after the real one (kexhq/kex#1013).
    std::unordered_set<std::string> documentedSignatures;
    auto add = [&](const std::string& module, const std::string& name,
                   const SourceLocation& location, bool signature) {
        auto docs = documentationBeforeSource(source, location);
        if (module.empty() || docs.empty()) {
            return;
        }
        const auto key = module + "." + name;
        auto& entries = result[key];
        if (signature) {
            if (documentedSignatures.insert(key).second) {
                entries.clear();
            }
        } else if (documentedSignatures.contains(key)) {
            return;
        }
        if (std::find(entries.begin(), entries.end(), docs) == entries.end()) {
            entries.push_back(std::move(docs));
        }
    };
    std::function<void(const ast::VisibilityBlock&, const std::string&)> collectVisibility;
    collectVisibility = [&](const ast::VisibilityBlock& block, const std::string& module) {
        for (const auto& item : block.items) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if (!node) {
                        return;
                    }
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                        add(module, node->name, node->location, false);
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeAnnotation>>) {
                        if (node->type) {
                            add(module, node->name, node->type->location, true);
                        }
                    }
                },
                item);
        }
    };
    auto makeTargetName = [](const ast::MakeDef& make) { return makeTargetLeaf(make.target); };
    auto collectMake = [&](const ast::MakeDef& make, const std::string& owner) {
        const auto target = owner.empty() ? makeTargetName(make) : owner;
        if (target.empty()) {
            return;
        }
        for (const auto& item : make.body) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if (!node) {
                        return;
                    }
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                        add(target, node->name, node->location, false);
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeAnnotation>>) {
                        if (node->type) {
                            add(target, node->name, node->type->location, true);
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                        collectVisibility(*node, target);
                    }
                },
                item);
        }
    };
    std::function<void(const ast::ModuleDef&, const std::string&)> collectModule;
    collectModule = [&](const ast::ModuleDef& module, const std::string& parent) {
        const auto qualified = parent.empty() || module.name.find('.') != std::string::npos
                                   ? module.name
                                   : parent + "." + module.name;
        for (const auto& item : module.body) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if (!node) {
                        return;
                    }
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                        collectModule(*node, qualified);
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                        add(qualified, node->name, node->location, false);
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeAnnotation>>) {
                        if (node->type) {
                            add(qualified, node->name, node->type->location, true);
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                        collectVisibility(*node, qualified);
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::MakeDef>>) {
                        collectMake(*node, qualified);
                    }
                },
                item);
        }
    };
    for (const auto& item : program.items) {
        if (const auto* module = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item);
            module && *module) {
            collectModule(**module, "");
        } else if (const auto* make = std::get_if<std::unique_ptr<ast::MakeDef>>(&item);
                   make && *make) {
            collectMake(**make, "");
        }
    }
    return result;
}

// The documentation of each function `program` declares, by the line each of
// its clauses starts on: the comment above its signature line where that is
// documented (kexhq/kex#1013), else the one above its first `let`. A block's
// signature line and definitions pair by the block they share.
auto documentationByDeclaration(const ast::Program& program, std::string_view source)
    -> std::unordered_map<int, std::string> {
    std::unordered_map<int, std::string> result;
    const auto block = [&](const auto& items, const auto& self) -> void {
        std::unordered_map<std::string, std::string> signatures;
        // Each signature line, and what its definition says when it says nothing.
        std::vector<const ast::TypeAnnotation*> annotations;
        std::unordered_map<std::string, std::string> definitions;
        for (const auto& item : items) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeAnnotation>>) {
                        if (node) {
                            annotations.push_back(node.get());
                            if (auto docs = documentationBeforeSource(source, node->location);
                                !docs.empty()) {
                                signatures.emplace(node->name, std::move(docs));
                            }
                        }
                    }
                },
                item);
        }
        for (const auto& item : items) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if (!node) {
                        return;
                    }
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                        const auto signature = signatures.find(node->name);
                        const auto docs = signature != signatures.end()
                                              ? signature->second
                                              : documentationBeforeSource(source, node->location);
                        if (docs.empty()) {
                            return;
                        }
                        definitions.emplace(node->name, docs);
                        result.emplace(node->nameLocation.line, docs);
                        result.emplace(node->location.line, docs);
                        for (const auto& clause : node->clauses) {
                            result.emplace(clause.location.line, docs);
                        }
                    } else if constexpr (
                        std::is_same_v<T, std::unique_ptr<ast::ModuleDef>> ||
                        std::is_same_v<T, std::unique_ptr<ast::MakeDef>> ||
                        std::is_same_v<T, std::unique_ptr<ast::TraitDef>>) {
                        self(node->body, self);
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                        self(node->items, self);
                    }
                },
                item);
        }
        for (const auto* annotation : annotations) {
            if (const auto documented = signatures.find(annotation->name);
                documented != signatures.end()) {
                result.emplace(annotation->location.line, documented->second);
            } else if (const auto defined = definitions.find(annotation->name);
                       defined != definitions.end()) {
                result.emplace(annotation->location.line, defined->second);
            }
        }
    };
    block(program.items, block);
    return result;
}

auto standardLibraryDocumentation() -> std::unordered_map<std::string, std::vector<std::string>> {
    std::unordered_map<std::string, std::vector<std::string>> result;
    auto files = standardLibrarySourceFiles();
    for (const auto& file : preludeSourceFiles()) {
        if (std::find(files.begin(), files.end(), file) == files.end()) {
            files.push_back(file);
        }
    }
    for (const auto& path : files) {
        std::ifstream input(path);
        if (!input) {
            continue;
        }
        std::string source(
            (std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        for (auto& [name, entries] : sourceDocumentation(source)) {
            auto& destination = result[name];
            for (auto& docs : entries) {
                if (std::find(destination.begin(), destination.end(), docs) == destination.end()) {
                    destination.push_back(std::move(docs));
                }
            }
        }
        for (auto& [name, entries] : qualifiedSourceDocumentation(source, path)) {
            auto& destination = result[name];
            for (auto& docs : entries) {
                if (std::find(destination.begin(), destination.end(), docs) == destination.end()) {
                    destination.push_back(std::move(docs));
                }
            }
        }
    }
    return result;
}

auto sourceParameterNames(const std::string& source)
    -> std::unordered_map<std::string, std::vector<std::vector<std::string>>> {
    std::unordered_map<std::string, std::vector<std::vector<std::string>>> result;
    std::istringstream input(source);
    std::string line;
    while (std::getline(input, line)) {
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos) {
            continue;
        }
        auto declaration = std::string_view(line).substr(first);
        // `foul` REPLACES `let` on a definition, it does not precede it. When
        // module-level foulness went away every effectful stdlib function was
        // respelled `foul name(...)`, and requiring a `let` after the prefix
        // dropped all of their parameter names from completion.
        if (declaration.rfind("foul ", 0) == 0) {
            declaration.remove_prefix(5);
        } else if (declaration.rfind("let ", 0) == 0) {
            declaration.remove_prefix(4);
        } else {
            continue;
        }
        const auto open = declaration.find('(');
        const auto close = open == std::string_view::npos ? std::string_view::npos
                                                          : declaration.find(')', open + 1);
        if (open == std::string_view::npos || close == std::string_view::npos) {
            continue;
        }
        auto name = std::string(declaration.substr(0, open));
        while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) {
            name.pop_back();
        }
        if (name.empty()) {
            continue;
        }
        std::vector<std::string> params;
        auto arguments = declaration.substr(open + 1, close - open - 1);
        size_t start = 0;
        while (start < arguments.size()) {
            auto end = arguments.find(',', start);
            if (end == std::string_view::npos) {
                end = arguments.size();
            }
            auto parameter = arguments.substr(start, end - start);
            const auto paramFirst = parameter.find_first_not_of(" \t");
            if (paramFirst != std::string_view::npos) {
                parameter.remove_prefix(paramFirst);
                const auto paramEnd = parameter.find_first_of(":= \t");
                auto paramName = std::string(parameter.substr(0, paramEnd));
                if (!paramName.empty() && paramName != "_") {
                    params.push_back(std::move(paramName));
                }
            }
            start = end + 1;
        }
        auto& overloads = result[name];
        if (std::find(overloads.begin(), overloads.end(), params) == overloads.end()) {
            overloads.push_back(std::move(params));
        }
    }
    return result;
}

auto standardLibraryParameterNames()
    -> std::unordered_map<std::string, std::vector<std::vector<std::string>>> {
    std::unordered_map<std::string, std::vector<std::vector<std::string>>> result;
    auto files = standardLibrarySourceFiles();
    for (const auto& file : preludeSourceFiles()) {
        if (std::find(files.begin(), files.end(), file) == files.end()) {
            files.push_back(file);
        }
    }
    for (const auto& path : files) {
        std::ifstream input(path);
        if (!input) {
            continue;
        }
        std::string source(
            (std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        for (auto& [name, overloads] : sourceParameterNames(source)) {
            auto& destination = result[name];
            for (auto& params : overloads) {
                if (std::find(destination.begin(), destination.end(), params) ==
                    destination.end()) {
                    destination.push_back(std::move(params));
                }
            }
        }
    }
    return result;
}

auto functionDetail(
    const ast::FunctionDef& function,
    const std::vector<semantic::Signature>& signatures,
    const semantic::Analyzer& analyzer,
    const std::string& servingTarget = {}) -> std::string {
    std::string result;
    // Clauses under one declaration all answer its signature: once, not per clause.
    std::vector<std::string> shown;
    for (const auto& signature : signatures) {
        std::string line;
        if (signature.isFoul || function.isFoul) {
            line += "foul ";
        }
        if (function.isSlot) {
            line += "slot ";
        }
        line += analyzer.displaySignature(function.name, signature);
        if (std::find(shown.begin(), shown.end(), line) != shown.end()) {
            continue;
        }
        if (!result.empty()) {
            result += '\n';
        }
        result += line;
        shown.push_back(std::move(line));
    }
    // A slot is called by its sender, through the server: what it answers
    // there (requirement 14 of kexhq/kex#1023).
    if (function.isSlot && !servingTarget.empty()) {
        const auto receiver = semantic::Type::named(servingTarget);
        for (const auto& signature : signatures) {
            // A make function's signature leaves its receiver out.
            auto handler = signature;
            handler.params.insert(handler.params.begin(), receiver);
            const auto sent = semantic::senderSignature(
                handler, receiver, !function.isAsync,
                [](const semantic::TypePtr& type) { return type; });
            result += "\n# its sender: foul " + analyzer.displaySignature(function.name, sent);
        }
    }
    // The parameters it runs: calling it is as foul as what they are handed,
    // which no signature writes either (#142).
    if (const auto* runs = analyzer.transparentParams(function.name);
        runs && !function.clauses.empty()) {
        const auto& params = function.clauses.front().params;
        for (const auto index : *runs) {
            if (index < params.size() && params[index].name) {
                result += "\nfoul when `" + *params[index].name + "` carries an effect";
            }
        }
    }
    // A capability requirement is written nowhere in the source — that is the
    // point of the feature — so hover is where a reader learns it, together
    // with the chain that explains why this function has it (kexhq/kex#143).
    if (const auto* capabilities = analyzer.requiredCapabilities(function)) {
        for (const auto& [capability, _] : *capabilities) {
            result += "\nrequires " + capability;
            for (const auto& [caller, via] : analyzer.capabilityChain(function, capability)) {
                result += via.empty() ? "\n  \u2190 " + caller + " uses " + capability
                                      : "\n  \u2190 " + caller + " calls " + via;
            }
        }
    }
    return result;
}

// What a block a value holds requires (§8.3): one line per capability, for
// a hover. Empty for anything else.
auto capabilitiesLine(const semantic::TypePtr& type) -> std::string {
    const auto* function = type ? std::get_if<semantic::FuncType>(&type->kind) : nullptr;
    std::string lines;
    if (function) {
        for (const auto& capability : function->capabilities) {
            lines += "\nrequires " + capability;
        }
    }
    return lines;
}

auto importedAdtScore(const semantic::ImportedADT& adt) -> size_t {
    size_t score = adt.typeParamNames.size() * 8 + adt.constructorParamTypes.size() * 4 +
                   adt.constructorTypeParamSlots.size() * 2;
    for (const auto& [_, params] : adt.constructorParamTypes) {
        score += params.size();
    }
    return score;
}

auto importedAdtNamed(const semantic::ImportedInterfaces& interfaces, const std::string& name)
    -> const semantic::ImportedADT* {
    const semantic::ImportedADT* result = nullptr;
    for (const auto& adt : interfaces.adts) {
        if (adt.name == name && (!result || importedAdtScore(adt) > importedAdtScore(*result))) {
            result = &adt;
        }
    }
    return result;
}

auto importedAdtWithConstructor(
    const semantic::ImportedInterfaces& interfaces, const std::string& constructor)
    -> const semantic::ImportedADT* {
    const semantic::ImportedADT* result = nullptr;
    for (const auto& adt : interfaces.adts) {
        if (std::find(adt.constructors.begin(), adt.constructors.end(), constructor) !=
                adt.constructors.end() &&
            (!result || importedAdtScore(adt) > importedAdtScore(*result))) {
            result = &adt;
        }
    }
    return result;
}

auto importedAdtTypeParameters(const semantic::ImportedADT& adt) -> std::vector<std::string> {
    if (!adt.typeParamNames.empty()) {
        return adt.typeParamNames;
    }
    std::vector<std::string> result;
    result.reserve(adt.typeParamCount);
    for (size_t i = 0; i < adt.typeParamCount; ++i) {
        result.push_back(std::string(1, static_cast<char>('A' + i % 26)));
    }
    return result;
}

auto importedAdtType(const semantic::ImportedADT& adt, const std::vector<std::string>& parameters)
    -> std::string {
    std::string result = adt.name;
    if (!parameters.empty()) {
        result += '<';
        for (size_t i = 0; i < parameters.size(); ++i) {
            if (i) {
                result += ", ";
            }
            result += parameters[i];
        }
        result += '>';
    }
    return result;
}

auto importedConstructorParameters(
    const semantic::ImportedADT& adt,
    const std::string& constructor,
    const std::vector<std::string>& typeParameters) -> std::vector<std::string> {
    std::vector<std::string> result;
    const auto slots = adt.constructorTypeParamSlots.find(constructor);
    const auto exact = adt.constructorParamTypes.find(constructor);
    size_t count = 0;
    if (auto arity = adt.constructorArities.find(constructor);
        arity != adt.constructorArities.end()) {
        count = static_cast<size_t>(std::max(0, arity->second));
    }
    if (slots != adt.constructorTypeParamSlots.end()) {
        count = std::max(count, slots->second.size());
    }
    if (exact != adt.constructorParamTypes.end()) {
        count = std::max(count, exact->second.size());
    }
    for (size_t i = 0; i < count; ++i) {
        const int slot = slots != adt.constructorTypeParamSlots.end() && i < slots->second.size()
                             ? slots->second[i]
                             : -1;
        if (slot >= 0 && static_cast<size_t>(slot) < typeParameters.size()) {
            result.push_back(typeParameters[slot]);
        } else if (exact != adt.constructorParamTypes.end() && i < exact->second.size()) {
            result.push_back(semantic::typeToString(exact->second[i]));
        } else {
            result.push_back("Any");
        }
    }
    return result;
}

auto importedAdtDetail(const semantic::ImportedADT& adt) -> std::string {
    const auto typeParameters = importedAdtTypeParameters(adt);
    std::string result = "type " + importedAdtType(adt, typeParameters) + " =";
    for (size_t i = 0; i < adt.constructors.size(); ++i) {
        const auto& constructor = adt.constructors[i];
        result += i == 0 ? "\n  " : "\n| ";
        result += constructor;
        const auto params = importedConstructorParameters(adt, constructor, typeParameters);
        if (!params.empty()) {
            result += '(';
            for (size_t p = 0; p < params.size(); ++p) {
                if (p) {
                    result += ", ";
                }
                result += params[p];
            }
            result += ')';
        }
    }
    return result;
}

auto importedConstructorDetail(const semantic::ImportedADT& adt, const std::string& constructor)
    -> std::string {
    const auto typeParameters = importedAdtTypeParameters(adt);
    const auto params = importedConstructorParameters(adt, constructor, typeParameters);
    std::string result = constructor + " : ";
    for (const auto& param : params) {
        result += param + " -> ";
    }
    return result + importedAdtType(adt, typeParameters);
}

// The declared type of one field of a record symbol (SymbolInfo::fields), or
// "". Hovering a field used to answer with whatever global function shared its
// name — `b.size` reported `foul size : String -> Integer?` — because a field
// is not a symbol in its own right and the name-based lookup was all there was.
auto fieldTypeOf(const semantic::SymbolInfo& record, const std::string& field) -> std::string {
    for (const auto& [name, type] : record.fields) {
        if (name == field) {
            return type;
        }
    }
    return {};
}

// The modules the `using`s in force at `line`:`column` bring in, as the
// checker scoped the nearest expression there (the first after it, above
// the first expression).
auto modulesInScope(const Document& document, int line, int column)
    -> std::unordered_set<std::string> {
    const auto& positions = document.scopePositions;
    if (positions.empty()) {
        return {};
    }
    auto after = std::upper_bound(
        positions.begin(), positions.end(),
        std::tuple<int, int, std::size_t>{line, column, static_cast<std::size_t>(-1)});
    const auto& [_, __, context] = after == positions.begin() ? *after : *std::prev(after);
    return document.scopeModules[context];
}

// The type of the `serving` block declaring the slot `name` on `line`, by its
// `let` or its `::>` line, as the program declares it; "" for none. By text it
// was the word after the nearest `serving ` above, a nested block's or none.
auto servingTargetDeclaring(const ast::Program& program, int line, const std::string& name)
    -> std::string {
    std::string target;
    ast::forEachDeclared<ast::MakeDef>(program, [&](const ast::MakeDef& make) {
        if (!target.empty() || !make.isServing) {
            return;
        }
        for (const auto& item : make.body) {
            bool declares = false;
            if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item);
                fn && *fn && (*fn)->isSlot && (*fn)->name == name) {
                declares = (*fn)->nameLocation.line == line || (*fn)->location.line == line;
            } else if (const auto* ann = std::get_if<std::unique_ptr<ast::TypeAnnotation>>(&item);
                       ann && *ann && (*ann)->name == name) {
                declares = (*ann)->location.line == line;
            }
            if (!declares) {
                continue;
            }
            if (const auto written = writtenMakeTarget(make.target)) {
                target = written->dotted();
            }
            return;
        }
    });
    return target;
}

// Whether the word at this position is a KEY in a map literal (`{ name: "Ada" }`)
// rather than a reference to anything. A key is an atom, and it declares
// nothing — but a name-based lookup happily found a same-named export and
// answered with its signature and prose: `name` reported OptionParser's
// documentation about `kex install`.
auto isMapKeyPosition(
    const std::string& source, unsigned int line, unsigned int byteColumn, size_t wordLength)
    -> bool {
    size_t lineStart = 0;
    for (unsigned int current = 1; current < line; ++current) {
        const auto newline = source.find('\n', lineStart);
        if (newline == std::string::npos) {
            return false;
        }
        lineStart = newline + 1;
    }
    if (byteColumn == 0) {
        return false;
    }
    const size_t start = lineStart + byteColumn - 1;
    size_t after = start + wordLength;
    while (after < source.size() && source[after] == ' ') {
        ++after;
    }
    // `name:` — but not `name ::` or a `?:` conditional.
    if (after >= source.size() || source[after] != ':') {
        return false;
    }
    // Not `::`, and not the `:>` of a function declaration.
    if (after + 1 < source.size() && (source[after + 1] == ':' || source[after + 1] == '>')) {
        return false;
    }
    size_t before = start;
    while (before > lineStart && source[before - 1] == ' ') {
        --before;
    }
    if (before == lineStart) {
        return false;
    }
    const char opener = source[before - 1];
    return opener == '{' || opener == ',';
}

// The record a `{ … }` literal names, for a key at this position — `User` in
// `User { name: "Alice" }`. Empty for a plain map literal, whose keys really
// are atoms. Only the same line is examined; a literal opened on an earlier
// line simply falls back to the map reading.
auto literalRecordName(const std::string& source, unsigned int line, unsigned int byteColumn)
    -> std::string {
    size_t lineStart = 0;
    for (unsigned int current = 1; current < line; ++current) {
        const auto newline = source.find('\n', lineStart);
        if (newline == std::string::npos) {
            return {};
        }
        lineStart = newline + 1;
    }
    if (byteColumn == 0) {
        return {};
    }
    size_t i = lineStart + byteColumn - 1;
    // Back to the `{` that opened this literal, past any earlier `key: value,`.
    while (i > lineStart && source[i - 1] != '{') {
        --i;
    }
    if (i == lineStart || source[i - 1] != '{') {
        return {};
    }
    size_t brace = i - 1;
    while (brace > lineStart && source[brace - 1] == ' ') {
        --brace;
    }
    const size_t nameEnd = brace;
    while (brace > lineStart && (std::isalnum(static_cast<unsigned char>(source[brace - 1])) ||
                                 source[brace - 1] == '_' || source[brace - 1] == '.')) {
        --brace;
    }
    if (brace == nameEnd) {
        return {};
    }
    auto name = source.substr(brace, nameEnd - brace);
    // A record name is capitalised; anything else is not a record literal.
    if (name.empty() || !kex::startsUppercase(name)) {
        return {};
    }
    return name;
}

// `size : Integer` in a record body declares a field. Like a map key it is not
// a reference, so the same name-based lookup answered with an unrelated
// export — hovering `size` reported `foul size : String -> Integer?`. Returns
// the declared type as written, or empty when this is not such a line.
auto declaredFieldType(
    const std::string& source, unsigned int line, unsigned int byteColumn, size_t wordLength)
    -> std::string {
    size_t lineStart = 0;
    for (unsigned int current = 1; current < line; ++current) {
        const auto newline = source.find('\n', lineStart);
        if (newline == std::string::npos) {
            return {};
        }
        lineStart = newline + 1;
    }
    if (byteColumn == 0) {
        return {};
    }
    const size_t start = lineStart + byteColumn - 1;
    // Nothing but indentation may precede it: an expression that happens to
    // contain `x : y` is not a declaration.
    for (size_t i = lineStart; i < start; ++i) {
        if (source[i] != ' ' && source[i] != '\t') {
            return {};
        }
    }
    size_t after = start + wordLength;
    while (after < source.size() && source[after] == ' ') {
        ++after;
    }
    if (after >= source.size() || source[after] != ':') {
        return {};
    }
    // `push :> X -> [X]` DECLARES a function, not a field: taking the text after
    // the colon there produced the nonsense `push : > X -> [X]`.
    if (after + 1 < source.size() && (source[after + 1] == ':' || source[after + 1] == '>')) {
        return {};
    }
    ++after;
    while (after < source.size() && source[after] == ' ') {
        ++after;
    }
    const auto lineEnd = source.find('\n', after);
    auto text =
        source.substr(after, (lineEnd == std::string::npos ? source.size() : lineEnd) - after);
    // A default value is not part of the type: `count : Integer = 0`.
    if (const auto equals = text.find('='); equals != std::string::npos) {
        text = text.substr(0, equals);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.pop_back();
    }
    return text;
}

// Module names this file opted into with `using`. Read from the text rather
// than the AST so it still answers while the buffer is mid-edit and cannot be
// parsed — which is exactly when an editor asks about a symbol.
auto documentImports(const std::string& source) -> std::unordered_set<std::string> {
    std::unordered_set<std::string> modules;
    size_t lineStart = 0;
    while (lineStart <= source.size()) {
        const auto newline = source.find('\n', lineStart);
        const auto end = newline == std::string::npos ? source.size() : newline;
        size_t i = lineStart;
        while (i < end && std::isspace(static_cast<unsigned char>(source[i]))) {
            ++i;
        }
        if (source.compare(i, 6, "using ") == 0) {
            i += 6;
            while (i < end && std::isspace(static_cast<unsigned char>(source[i]))) {
                ++i;
            }
            const size_t nameStart = i;
            while (i < end && (std::isalnum(static_cast<unsigned char>(source[i])) ||
                               source[i] == '_' || source[i] == '.')) {
                ++i;
            }
            if (i > nameStart) {
                modules.insert(source.substr(nameStart, i - nameStart));
            }
        }
        if (newline == std::string::npos) {
            break;
        }
        lineStart = newline + 1;
    }
    return modules;
}

// The shared recovery analysis, checking through a Workspace kept between
// calls so the module sources are parsed once rather than per keystroke.
auto recoveredReceiverQualifier(
    const std::string& source,
    const std::string& path,
    const DotReceiver& receiver,
    size_t cursor,
    const semantic::ImportedInterfaces* interfaces,
    const std::vector<std::string>& moduleRoots) -> std::string {
    static Workspace recoveryDb;
    recoveryDb.setImportedInterfaces(interfaces);
    recoveryDb.setModuleRoots(moduleRoots);
    const semantic::CompletionChecker check =
        [&](const std::string& file,
            const std::string& text) -> std::optional<semantic::CheckedSource> {
        recoveryDb.updateFile(file, text);
        auto* state = recoveryDb.fileState(file);
        if (!state) {
            return std::nullopt;
        }
        auto analyzer = std::make_shared<semantic::Analyzer>(interfaces);
        analyzer->analyze(state->ast);
        // The program is the index's, which outlives the call.
        return semantic::CheckedSource{
            std::shared_ptr<ast::Program>(std::shared_ptr<void>{}, &state->ast), analyzer, nullptr};
    };
    return semantic::recoveredReceiverQualifier(check, source, path, receiver, cursor, interfaces);
}

// The receiver's type, cheaply where possible. `recoveredReceiverQualifier`
// re-lexes, re-parses and re-analyzes the WHOLE buffer, which is fine once but
// not per keystroke: hovering in a 900-line file cost ~18ms a request, all of
// it that re-analysis. A receiver that is a plain identifier already has its
// type recorded from the last good analysis, so answer from that map first and
// keep the re-analysis for receivers it cannot describe — a call result, an
// index, a chain.
template <typename Document>
auto receiverQualifier(
    const Document& document,
    const DotReceiver& receiver,
    size_t cursor,
    const semantic::ImportedInterfaces* interfaces,
    const std::vector<std::string>& moduleRoots) -> std::string {
    if (!receiver.valid) {
        return {};
    }
    // The last good analysis already typed this expression; find it by where
    // it starts.
    const auto spanAt = [&](size_t offset) -> std::string {
        unsigned int line = 1;
        size_t lineStart = 0;
        for (size_t i = 0; i < offset; ++i) {
            if (document.text[i] == '\n') {
                ++line;
                lineStart = i + 1;
            }
        }
        auto span = document.receiverSpans.find(
            Document::receiverKey(line, static_cast<unsigned int>(offset - lineStart) + 1));
        return span == document.receiverSpans.end() ? std::string{} : span->second;
    };
    // The call's `(` first: for a chain that is where the OUTERMOST expression
    // is recorded, and its type is the one being completed against. The
    // receiver's start answers the plain `identifier.` case.
    if (receiver.callOpen) {
        if (auto qualifier = spanAt(receiver.callOpen); !qualifier.empty()) {
            return qualifier;
        }
        // A bare call (`words()`) is recorded where its name is.
        if (semantic::bareCallReceiver(document.text, receiver)) {
            if (auto qualifier = spanAt(receiver.start); !qualifier.empty()) {
                return qualifier;
            }
        }
    } else if (auto qualifier =
                   receiver.member || receiver.bracketEnd ? std::string{} : spanAt(receiver.start);
               !qualifier.empty()) {
        // Only a receiver that is ONE expression is recorded at its start:
        // a chain's start is its root's, whose type is not the chain's.
        return qualifier;
    }

    const auto text = document.text.substr(receiver.start, receiver.dot - receiver.start);
    // A literal receiver needs no analysis to type: `36.hours` is an Integer
    // with a function on it, and the time files are full of them. They were the bulk of
    // the misses that fell through to re-analysis.
    if (!text.empty()) {
        if (text.front() == '"') {
            return "String";
        }
        if (std::isdigit(static_cast<unsigned char>(text.front()))) {
            const bool fractional = text.find('.') != std::string::npos;
            return fractional ? "Float" : "Integer";
        }
    }
    if (!text.empty() && text.find_first_of(" \t\n()[]{}.\"'`") == std::string::npos) {
        if (auto known = document.localReceiverTypes.find(text);
            known != document.localReceiverTypes.end() && !known->second.empty()) {
            return known->second;
        }
    }
    // Nothing recorded — the buffer may not have parsed since this expression
    // was written. Re-analyze with the half-typed member removed, once.
    if (auto cached = document.recoveredReceivers.find(receiver.start);
        cached != document.recoveredReceivers.end()) {
        return cached->second;
    }
    auto recovered = recoveredReceiverQualifier(
        document.text, document.path, receiver, cursor, interfaces, moduleRoots);
    document.recoveredReceivers.insert_or_assign(receiver.start, recovered);
    return recovered;
}

auto recoveredDotReceiverQualifier(
    const std::string& source,
    const std::string& path,
    std::string_view receiver,
    unsigned int protocolLine,
    unsigned int protocolCharacter,
    const semantic::ImportedInterfaces* interfaces) -> std::string {
    if (receiver.empty()) {
        return {};
    }
    size_t lineStart = 0;
    for (unsigned int current = 0; current < protocolLine; ++current) {
        const auto newline = source.find('\n', lineStart);
        if (newline == std::string::npos) {
            return {};
        }
        lineStart = newline + 1;
    }
    const auto lineEndPosition = source.find('\n', lineStart);
    const auto lineEnd = lineEndPosition == std::string::npos ? source.size() : lineEndPosition;
    const auto cursor = byteOffsetForUtf16Column(source, lineStart, lineEnd, protocolCharacter);
    if (!cursor || source[cursor - 1] != '.') {
        return {};
    }

    auto recovered = source;
    recovered.erase(cursor - 1, 1);
    Lexer lexer(recovered, path);
    Parser parser(lexer.tokenizeAll(), path);
    auto program = parser.parseProgram();
    if (!parser.diagnostics().empty()) {
        return {};
    }
    semantic::Analyzer analyzer(interfaces);
    analyzer.analyze(program);
    const auto receiverColumn = static_cast<int>(cursor - lineStart - receiver.size() + 1);
    for (const auto& [expression, _] : analyzer.typeMap()) {
        if (!expression || expression->location.line != static_cast<int>(protocolLine + 1) ||
            expression->location.column != receiverColumn) {
            continue;
        }
        const auto* identifier = std::get_if<ast::Identifier>(&expression->kind);
        if (!identifier || identifier->name != receiver) {
            continue;
        }
        return completionQualifierForType(analyzer.displayTypeOf(expression));
    }
    return {};
}

void enrichFunctionSymbols(FileState& state, const semantic::Analyzer& analyzer) {
    auto enrich = [&](const ast::FunctionDef& function) {
        const auto* signatures = analyzer.functionSignatures(&function);
        if (!signatures || signatures->empty()) {
            return;
        }
        // The symbol is declared at the name, where collectSymbols puts it.
        const auto& declared =
            function.nameLocation.line > 0 ? function.nameLocation : function.location;
        // Found by where this `let` is written: a symbol sits at its first
        // definition, or at the declaration (`f : A -> B`) when there is one.
        const auto writtenHere = [&](const SourceLocation& at) {
            return at.line == declared.line && at.column == declared.column;
        };
        for (auto& symbol : state.symbols) {
            if (symbol.name != function.name ||
                std::none_of(
                    symbol.functionDefinitions.begin(), symbol.functionDefinitions.end(),
                    writtenHere)) {
                continue;
            }
            symbol.detail = functionDetail(function, *signatures, analyzer, symbol.makeTarget);
            symbol.type =
                semantic::Type::func(signatures->front().params, signatures->front().result);
            for (size_t i = 0; i < symbol.params.size() && i < signatures->front().params.size();
                 ++i) {
                symbol.params[i].second = signatures->front().params[i];
            }
            break;
        }
    };
    ast::forEachFunction(state.ast, enrich);
}

// One inlay hint per function that needs a capability, at its head.
auto capabilityHintsOf(
    const ast::Program& program, const semantic::Analyzer& analyzer, const std::string& path)
    -> std::vector<Document::CapabilityHint> {
    std::vector<Document::CapabilityHint> hints;
    ast::forEachFunction(program, [&](const ast::FunctionDef& function) {
        const auto needs = analyzer.requiredCapabilities(function);
        const auto& head =
            function.nameLocation.line > 0 ? function.nameLocation : function.location;
        // A companion's functions are merged in, and hinted in their own file.
        if (!needs || head.line <= 0 || head.file != path) {
            return;
        }
        std::string label = "requires";
        for (const auto& [capability, _] : *needs) {
            label += (label == "requires" ? " " : ", ") + capability;
        }
        hints.push_back({static_cast<unsigned int>(head.line - 1), std::move(label)});
    });
    return hints;
}

// A checked file's record fields as the checker resolved them, in place of
// the types the declarations wrote.
void enrichRecordSymbols(FileState& state, const semantic::Analyzer& analyzer) {
    ast::forEachDeclared<ast::RecordDef>(state.ast, [&](const ast::RecordDef& record) {
        for (auto& symbol : state.symbols) {
            if (symbol.kind != semantic::SymbolKind::Record || symbol.name != record.name ||
                symbol.definition.line != record.location.line ||
                symbol.definition.column != record.location.column) {
                continue;
            }
            const auto key =
                symbol.module.empty() ? symbol.name : symbol.module + "." + symbol.name;
            for (auto& [field, type] : symbol.fields) {
                if (const auto checked =
                        analyzer.checker().recordFieldType(key, field, record.typeParams);
                    checked && !std::holds_alternative<semantic::UnknownType>(checked->kind)) {
                    type = semantic::typeToString(checked);
                }
            }
            break;
        }
    });
}

// What navigation reads of a checked document, from the checker: where the
// local each name use means is bound, the places locals and fields are
// declared, and the record each field read reads. `replace` when the
// analysis is a good one; a buffer that did not parse keeps the last.
void recordNavigation(
    Document& document,
    const semantic::Analyzer& analyzer,
    const ast::Program& program,
    bool replace) {
    document.checked = replace;
    // Locals, as the checker bound them: a use to its binding, and the
    // bindings themselves, each at the name as written.
    if (replace) {
        document.localDefinitions.clear();
        document.bindingSites.clear();
        document.fieldReads.clear();
        document.fieldReadTypes.clear();
        document.recordKeys.clear();
        document.typeReferences.clear();
        document.typeIdentities.clear();
        document.typeLetters.clear();
        document.implementedTraits.clear();
        document.scopeModules.clear();
        document.scopePositions.clear();
        document.replyContracts.clear();
        document.ownDotCalls.clear();
        document.moduleReferences.clear();
    }
    for (const auto& [use, bound] : analyzer.checker().localDefinitions()) {
        // A name read, or a call through a local binding (`f(2)`).
        const auto* identifier = use ? std::get_if<ast::Identifier>(&use->kind) : nullptr;
        const auto* call = use ? std::get_if<ast::FunctionCall>(&use->kind) : nullptr;
        if ((!identifier && !call) || use->location.file != document.path) {
            continue;
        }
        const auto declared =
            atDeclaredName(document.text, bound, identifier ? identifier->name : call->name);
        document.localDefinitions.insert_or_assign(
            Document::receiverKey(
                static_cast<unsigned int>(use->location.line),
                static_cast<unsigned int>(use->location.column)),
            std::pair{declared.line, declared.column});
    }
    // A record's field declarations are their own definitions.
    ast::forEachDeclared<ast::RecordDef>(program, [&](const ast::RecordDef& record) {
        if (record.location.file != document.path) {
            return;
        }
        for (const auto& field : record.fields) {
            if (const auto at = fieldDeclaration(document.text, record.location, field.name)) {
                document.bindingSites.insert(
                    Document::receiverKey(
                        static_cast<unsigned int>(at->line),
                        static_cast<unsigned int>(at->column)));
            }
        }
    });
    for (const auto& [expression, decided] : analyzer.decidedCalls()) {
        if (expression && decided.kind == semantic::CallKind::ModuleReference &&
            std::holds_alternative<ast::UpperIdentifier>(expression->kind) &&
            expression->location.file == document.path) {
            document.moduleReferences.insert_or_assign(
                Document::receiverKey(
                    static_cast<unsigned int>(expression->location.line),
                    static_cast<unsigned int>(expression->location.column)),
                decided.owner);
        }
        const auto* call = expression ? std::get_if<ast::DotCall>(&expression->kind) : nullptr;
        if (!call || call->nameLocation.line == 0 || expression->location.file != document.path) {
            continue;
        }
        const auto at = Document::receiverKey(
            static_cast<unsigned int>(call->nameLocation.line),
            static_cast<unsigned int>(call->nameLocation.column));
        if (decided.kind == semantic::CallKind::ModuleReference) {
            // `HTTP` of `Net.HTTP.get(url)`.
            document.moduleReferences.insert_or_assign(at, decided.owner);
        } else if (decided.kind == semantic::CallKind::FieldRead) {
            document.fieldReads.insert_or_assign(at, decided.owner);
            if (const auto read = analyzer.typeMap().find(expression);
                read != analyzer.typeMap().end() && read->second) {
                // `@name`, shown as it is written.
                const bool isAtField =
                    call->receiver && std::holds_alternative<ast::ThisExpr>(call->receiver->kind) &&
                    call->nameLocation.column == expression->location.column + 1;
                document.fieldReadTypes.insert_or_assign(
                    at, (isAtField ? "@" : "") + call->name + " : " +
                            semantic::typeToString(read->second));
            }
        } else if (decided.kind == semantic::CallKind::MakeFunction) {
            document.ownDotCalls.insert_or_assign(at, decided.owner);
        }
    }
    // A read refused because the receiver is optional: still that field.
    for (const auto& [expression, field] : analyzer.checker().optionalFields()) {
        const auto* call = expression ? std::get_if<ast::DotCall>(&expression->kind) : nullptr;
        if (!call || call->nameLocation.line == 0 || expression->location.file != document.path) {
            continue;
        }
        const auto at = Document::receiverKey(
            static_cast<unsigned int>(call->nameLocation.line),
            static_cast<unsigned int>(call->nameLocation.column));
        document.fieldReads.insert_or_assign(at, field.record);
        const bool unknown =
            !field.type || std::holds_alternative<semantic::UnknownType>(field.type->kind);
        document.fieldReadTypes.insert_or_assign(
            at, call->name + " : " + (unknown ? "Any" : semantic::typeToString(field.type)));
    }
    for (const auto& key : analyzer.checker().recordKeys()) {
        if (key.location.file != document.path) {
            continue;
        }
        const auto at = Document::receiverKey(
            static_cast<unsigned int>(key.location.line),
            static_cast<unsigned int>(key.location.column));
        document.fieldReads.insert_or_assign(at, key.record);
        document.recordKeys.insert_or_assign(
            at, key.field + " : " + semantic::typeToString(key.type));
    }
    for (const auto& reference : analyzer.checker().typeReferences()) {
        if (reference.location.file != document.path || !reference.type) {
            continue;
        }
        const auto at = Document::receiverKey(
            static_cast<unsigned int>(reference.location.line),
            static_cast<unsigned int>(reference.location.column));
        if (const auto* reply = std::get_if<semantic::NamedType>(&reference.type->kind);
            reply && reply->name == "Reply" && reply->typeArgs.size() == 1 &&
            (reference.makeType || !document.replyContracts.contains(at))) {
            document.replyContracts.insert_or_assign(
                at, std::pair{
                        semantic::typeToString(reply->typeArgs.front()),
                        reference.makeType ? semantic::typeToString(reference.makeType)
                                           : std::string("State")});
        }
        // Resolved where no `make` block was in scope yet: not its meaning.
        if (semantic::isThisPlaceholder(reference.type)) {
            continue;
        }
        document.typeReferences.insert_or_assign(at, semantic::typeToString(reference.type));
        if (std::holds_alternative<semantic::TypeVar>(reference.type->kind)) {
            document.typeLetters.insert(at);
        }
        if (const auto* named = std::get_if<semantic::NamedType>(&reference.type->kind)) {
            document.typeIdentities.insert_or_assign(at, named->name);
        } else if (
            const auto* bound = std::get_if<semantic::ConstrainedType>(&reference.type->kind)) {
            document.typeIdentities.insert_or_assign(at, bound->traitName);
        }
    }
    if (replace) {
        for (const auto& context : analyzer.checker().scopeContexts()) {
            auto& modules = document.scopeModules.emplace_back();
            for (const auto& selection : context.imports) {
                modules.insert(selection.module);
            }
        }
        for (const auto& [expression, names] : analyzer.checker().scopeNames()) {
            if (expression && expression->location.file == document.path &&
                names.context < document.scopeModules.size()) {
                document.scopePositions.emplace_back(
                    expression->location.line, expression->location.column, names.context);
            }
        }
        std::sort(document.scopePositions.begin(), document.scopePositions.end());
    }
    // The traits a `make` block implements, at each name after `implement:`:
    // the trait the checker resolved it to.
    for (const auto& [make, traits] : analyzer.checker().resolvedTraits()) {
        if (!make || make->location.file != document.path) {
            continue;
        }
        for (std::size_t i = 0; i < traits.size() && i < make->implementLocations.size(); ++i) {
            if (!traits[i].empty()) {
                document.implementedTraits.insert_or_assign(
                    Document::receiverKey(
                        static_cast<unsigned int>(make->implementLocations[i].line),
                        static_cast<unsigned int>(make->implementLocations[i].column)),
                    traits[i]);
            }
        }
    }
    // A bound's trait (`A is Comparable =>`, #651) reads as a name after
    // `implement:` does: hover and definition answer the trait it resolved.
    // So does one after `require:` (`trait Monoid, require: Semigroup`).
    for (const auto* sites :
         {&analyzer.checker().boundTraitSites(), &analyzer.checker().requiredTraitSites()}) {
        for (const auto& [where, trait] : *sites) {
            if (where.file == document.path && !trait.empty()) {
                document.implementedTraits.insert_or_assign(
                    Document::receiverKey(
                        static_cast<unsigned int>(where.line),
                        static_cast<unsigned int>(where.column)),
                    trait);
            }
        }
    }
    for (const auto& [name, where] : analyzer.checker().bindingSites()) {
        if (where.file != document.path) {
            continue;
        }
        const auto declared = atDeclaredName(document.text, where, name);
        document.bindingSites.insert(
            Document::receiverKey(
                static_cast<unsigned int>(declared.line),
                static_cast<unsigned int>(declared.column)));
    }
}

class Server {
public:
    Server(std::istream& input, std::ostream& output, const std::string& runtimeBeamDir)
        : m_stream(input, output),
          m_connection(m_stream),
          m_handler(m_connection, 0),
          m_interfaces(preludeSemanticInterfaces(runtimeBeamDir)),
          m_standardDocumentation(standardLibraryDocumentation()),
          m_standardParameterNames(standardLibraryParameterNames()) {
        m_db.setImportedInterfaces(&m_interfaces);
        m_referenceDb.setImportedInterfaces(&m_interfaces);
        m_db.indexFiles(preludeSourceFiles());
        m_referenceDb.indexFiles(preludeSourceFiles());
        registerHandlers();
    }

    auto run() -> int {
        while (m_running) {
            m_handler.processIncomingMessages();
        }
        return m_cleanShutdown ? 0 : 1;
    }

private:
    struct IndexedCallReference {
        std::string ownerKey;
        SourceLocation location;
    };

    auto initialize(::lsp::InitializeParams&& params) -> ::lsp::requests::Initialize::Result {
        if (m_initialized) {
            throw ::lsp::RequestError(
                ::lsp::MessageError::InvalidRequest, "Kex language server is already initialized");
        }
        m_initialized = true;
        if (params.workspaceFolders && !params.workspaceFolders->isNull()) {
            for (const auto& folder : params.workspaceFolders->value()) {
                if (folder.uri.isFileUri()) {
                    m_workspaceRoots.push_back(folder.uri.fsPath());
                }
            }
        } else if (!params.rootUri.isNull() && params.rootUri->isFileUri()) {
            m_workspaceRoots.push_back(params.rootUri->fsPath());
        }
        m_configuredSourceRoots = configuredSourceRoots(params);
        // Snippets (`if ${1:condition}` ...) only reach a client that can expand
        // them; any other would insert the placeholders as text.
        if (params.capabilities.textDocument && params.capabilities.textDocument->completion &&
            params.capabilities.textDocument->completion->completionItem) {
            m_snippetSupport = params.capabilities.textDocument->completion->completionItem
                                   ->snippetSupport.value_or(false);
        }
        return {
            .capabilities =
                {
                    .positionEncoding = ::lsp::PositionEncodingKind::UTF16,
                    .textDocumentSync =
                        ::lsp::TextDocumentSyncOptions{
                            .openClose = true,
                            .change = ::lsp::TextDocumentSyncKind::Full,
                            .save = ::lsp::SaveOptions{.includeText = true},
                        },
                    .completionProvider =
                        ::lsp::CompletionOptions{
                            .triggerCharacters = ::lsp::Array<::lsp::String>{".", "@", " "},
                        },
                    .hoverProvider = true,
                    .signatureHelpProvider =
                        ::lsp::SignatureHelpOptions{
                            .triggerCharacters = ::lsp::Array<::lsp::String>{"(", ","},
                            .retriggerCharacters = ::lsp::Array<::lsp::String>{","},
                        },
                    .definitionProvider = true,
                    .referencesProvider = true,
                    // A `match` missing arms gets them as a quick fix.
                    // Each action says it is a quick fix; no kinds are listed here,
                    // since GCC 14 warns on the options temporary (alpine).
                    .codeActionProvider = true,
                    // Enter after a line opening a block writes its `end`.
                    .documentOnTypeFormattingProvider =
                        ::lsp::DocumentOnTypeFormattingOptions{.firstTriggerCharacter = "\n"},
                    .renameProvider = ::lsp::RenameOptions{.prepareProvider = true},
                    .inlayHintProvider = true,
                },
            .serverInfo =
                ::lsp::ServerInfo{
                    .name = "kex",
                    .version = versionNumber(),
                },
        };
    }

    // Every module-root derivation in the server goes through here, so a
    // dependency reachable to `tey build` is reachable to completion, hover,
    // go-to-definition and diagnostics alike.
    auto documentModuleRoots(const std::string& path) const -> std::vector<std::string> {
        return documentSearchPath(path, m_configuredSourceRoots);
    }

    // The same roots minus the standard library's. A stdlib module already
    // has a compiled interface; merging its SOURCE on top adds a second,
    // unannotated candidate for every function it defines, which is enough to
    // switch off a mismatch the interface alone reports correctly — writing
    // through a read-only FileHandle stopped being an error
    // (spec/typestate_survives_standin.kex). Merging is for the PROJECT's own
    // modules, which have no interface to consult.
    auto projectModuleRoots(const std::string& path) const -> std::vector<std::string> {
        return withoutStandardLibraryRoots(documentModuleRoots(path));
    }

    // `text`, read as `file`, checked the way the document itself is
    // (publishDiagnostics): with its companions, the project's modules merged
    // in, and its names recorded. What completion asks about a buffer the
    // editor holds mid-edit, so that its answer is the build's.
    auto checkAsDocument(const Document& document, const std::string& file, const std::string& text)
        -> std::optional<semantic::CheckedSource> {
        const module::Resolver::Remembering resolutions;
        m_recoveryDb.setImportedInterfaces(&m_interfaces);
        m_recoveryDb.setModuleRoots(documentModuleRoots(document.path));
        m_recoveryDb.updateFile(file, text, document.companions);
        auto* state = m_recoveryDb.fileState(file);
        if (!state) {
            return std::nullopt;
        }
        auto retained = std::make_shared<ProjectModules>();
        mergeProjectModules(state->ast, file, projectModuleRoots(file), &m_interfaces, *retained);
        auto analyzer = std::make_shared<semantic::Analyzer>(&m_interfaces);
        std::vector<std::string> entryFiles{file};
        entryFiles.insert(entryFiles.end(), document.companions.begin(), document.companions.end());
        analyzer->setEntryFiles(std::move(entryFiles));
        analyzer->setMissingModuleIsError(false);
        analyzer->setIndexesNames(true);
        analyzer->analyze(state->ast);
        // The program is the workspace's, which outlives the answer.
        return semantic::CheckedSource{
            std::shared_ptr<ast::Program>(std::shared_ptr<void>{}, &state->ast), analyzer,
            std::move(retained)};
    }

    // Quick fixes at a range: for the innermost `match` holding its start,
    // the arms it still owes (TypeChecker::owedArms), inserted before its
    // `end` with bodies that fail until they are written.
    auto codeActions(::lsp::CodeActionParams&& params)
        -> ::lsp::requests::TextDocument_CodeAction::Result {
        verifyInitialized();
        const auto found = m_documents.find(params.textDocument.uri.toString());
        if (found == m_documents.end() || !found->second.ketOriginalText.empty()) {
            return nullptr;
        }
        const auto& document = found->second;
        const auto& text = document.text;
        const auto at = byteOffsetAt(text, params.range.start);
        auto checked = checkAsDocument(document, document.path, text);
        if (!checked) {
            return nullptr;
        }
        const auto& types = checked->analyzer->typeMap();
        const ast::MatchExpr* match = nullptr;
        size_t matchStart = 0;
        size_t matchEnd = 0;
        for (const auto& [expression, _] : types) {
            if (!expression || expression->location.file != document.path ||
                expression->location.startOffset < 0) {
                continue;
            }
            const auto* candidate = std::get_if<ast::MatchExpr>(&expression->kind);
            const auto start = static_cast<size_t>(expression->location.startOffset);
            if (!candidate || start > at || (match && start <= matchStart)) {
                continue;
            }
            const auto end = closingEndOf(text, start);
            if (!end || *end < at) {
                continue;
            }
            match = candidate;
            matchStart = start;
            matchEnd = *end;
        }
        if (!match || !match->subject) {
            return nullptr;
        }
        const auto subject = types.find(match->subject.get());
        if (subject == types.end()) {
            return nullptr;
        }
        std::vector<Arm> arms;
        for (auto& owed : checked->analyzer->owedArms(*match, subject->second)) {
            arms.push_back({std::move(owed.name), owed.arity, owed.type});
        }
        if (arms.empty()) {
            return nullptr;
        }
        // The new arms line up with the first one written, or sit one step
        // in from `match` when there is none.
        std::string indent = lineIndentation(text, matchStart) + indentStep(text);
        if (!match->clauses.empty() && !match->clauses.front().patterns.empty() &&
            match->clauses.front().patterns.front() &&
            match->clauses.front().patterns.front()->location.startOffset >= 0) {
            indent = lineIndentation(
                text,
                static_cast<size_t>(match->clauses.front().patterns.front()->location.startOffset));
        }
        const auto endLine = positionAt(text, matchEnd);
        const ::lsp::Position insertAt{endLine.line, 0};
        ::lsp::Map<::lsp::DocumentUri, ::lsp::Array<::lsp::TextEdit>> changes;
        changes[params.textDocument.uri].push_back(
            {.range = {insertAt, insertAt}, .newText = armSource(arms, indent)});
        // The diagnostics this answers: those the client sent on the match's line.
        ::lsp::Array<::lsp::Diagnostic> answered;
        const auto matchLine = positionAt(text, matchStart).line;
        for (const auto& diagnostic : params.context.diagnostics) {
            if (diagnostic.range.start.line == matchLine) {
                answered.push_back(diagnostic);
            }
        }
        ::lsp::CodeAction action{
            .title = arms.size() == 1
                         ? "Add the missing match arm for " + arms.front().name
                         : "Add the " + std::to_string(arms.size()) + " missing match arms",
            .kind = ::lsp::CodeActionKind::QuickFix,
            .isPreferred = true,
            .edit = ::lsp::WorkspaceEdit{.changes = std::move(changes)},
        };
        if (!answered.empty()) {
            action.diagnostics = std::move(answered);
        }
        ::lsp::Array<::lsp::OneOf<::lsp::Command, ::lsp::CodeAction>> actions;
        actions.push_back(std::move(action));
        return actions;
    }

    // Enter after a line that opens a block: the `end` it lacks, level with
    // the line, and the new line indented one step in (endOnEnter).
    auto onTypeFormatting(::lsp::DocumentOnTypeFormattingParams&& params)
        -> ::lsp::requests::TextDocument_OnTypeFormatting::Result {
        verifyInitialized();
        const auto found = m_documents.find(params.textDocument.uri.toString());
        if (found == m_documents.end() || params.ch != "\n" ||
            !found->second.ketOriginalText.empty()) {
            return nullptr;
        }
        const auto& text = found->second.text;
        const auto cursor = byteOffsetAt(text, params.position);
        // One step inward as the editor's settings for this file say.
        const auto unit =
            params.options.insertSpaces
                ? std::string(params.options.tabSize ? params.options.tabSize : 2, ' ')
                : std::string("\t");
        const auto edit = endOnEnter(text, cursor, unit);
        if (!edit) {
            return nullptr;
        }
        ::lsp::Array<::lsp::TextEdit> edits;
        if (text.compare(edit->lineStart, edit->lineEnd - edit->lineStart, edit->indent) != 0) {
            edits.push_back({
                .range = {positionAt(text, edit->lineStart), positionAt(text, edit->lineEnd)},
                .newText = edit->indent,
            });
        }
        const auto closing = positionAt(text, edit->closingAt);
        edits.push_back({.range = {closing, closing}, .newText = edit->closing});
        return edits;
    }

    // The byte offset of an LSP position in `text`.
    static auto byteOffsetAt(const std::string& text, const ::lsp::Position& position) -> size_t {
        size_t lineStart = 0;
        for (unsigned int line = 0; line < position.line; ++line) {
            const auto newline = text.find('\n', lineStart);
            if (newline == std::string::npos) {
                return text.size();
            }
            lineStart = newline + 1;
        }
        const auto lineEnd = std::min(text.find('\n', lineStart), text.size());
        return byteOffsetForUtf16Column(text, lineStart, lineEnd, position.character);
    }

    // The LSP position of byte `offset` in `text`.
    static auto positionAt(const std::string& text, size_t offset) -> ::lsp::Position {
        offset = std::min(offset, text.size());
        const auto line = static_cast<int>(
            std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(offset), '\n'));
        const auto newline = offset == 0 ? std::string::npos : text.rfind('\n', offset - 1);
        const auto lineStart = newline == std::string::npos ? 0 : newline + 1;
        return {
            static_cast<unsigned int>(line),
            static_cast<unsigned int>(
                utf16Column(text, line + 1, static_cast<int>(offset - lineStart) + 1))};
    }

    // The parameter types the call before `cursor` passes the block it
    // takes (TypeChecker::blockParameterTypes): the word being typed is
    // replaced by an empty block, which is checked against what the call
    // expects. Empty when the call expects none, or the buffer cannot be
    // checked.
    auto blockParameterTypesAt(const Document& document, size_t cursor)
        -> std::vector<std::string> {
        const auto& text = document.text;
        cursor = std::min(cursor, text.size());
        auto wordStart = cursor;
        while (wordStart > 0 && (std::isalnum(static_cast<unsigned char>(text[wordStart - 1])) ||
                                 text[wordStart - 1] == '_')) {
            --wordStart;
        }
        auto probe = text;
        probe.replace(wordStart, cursor - wordStart, "do\nend");
        auto checked = checkAsDocument(document, document.path, probe);
        if (!checked) {
            return {};
        }
        for (const auto& [expression, _] : checked->analyzer->typeMap()) {
            if (expression && expression->location.file == document.path &&
                expression->location.startOffset == static_cast<int>(wordStart) &&
                std::holds_alternative<ast::Lambda>(expression->kind)) {
                return checked->analyzer->checker().blockParameterTypes(*expression);
            }
        }
        return {};
    }

    // The arms a `match` at `site` still owes, as snippets: the checker's
    // answer (TypeChecker::owedArms) for the subject's type there. The word
    // being typed is replaced by an arm that takes nothing (a guarded `_`),
    // so a match with no arms yet, or a header with no `do`, still parses.
    auto matchArmSnippets(const Document& document, size_t cursor, const MatchSite& site)
        -> std::vector<Snippet> {
        const auto& text = document.text;
        cursor = std::min(cursor, text.size());
        auto wordStart = cursor;
        while (wordStart > 0 && (std::isalnum(static_cast<unsigned char>(text[wordStart - 1])) ||
                                 text[wordStart - 1] == '_')) {
            --wordStart;
        }
        auto probe = text;
        probe.replace(
            wordStart, cursor - wordStart,
            site.header ? "do\n_ when false => 0\nend" : "_ when false => 0");
        auto checked = checkAsDocument(document, document.path, probe);
        if (!checked) {
            return {};
        }
        const auto& types = checked->analyzer->typeMap();
        for (const auto& [expression, _] : types) {
            if (!expression || expression->location.file != document.path ||
                expression->location.startOffset != static_cast<int>(site.matchOffset)) {
                continue;
            }
            const auto* match = std::get_if<ast::MatchExpr>(&expression->kind);
            if (!match || !match->subject) {
                continue;
            }
            const auto subject = types.find(match->subject.get());
            if (subject == types.end()) {
                return {};
            }
            std::vector<Arm> arms;
            for (auto& owed : checked->analyzer->owedArms(*match, subject->second)) {
                arms.push_back({std::move(owed.name), owed.arity, owed.type});
            }
            return armSnippets(text, cursor, site, arms);
        }
        return {};
    }

    // The functions a `make … implement:` block at `site` still owes its
    // traits, as snippets: what the checker reports missing
    // (TypeChecker::owedFunctions) for that block. The word being typed is
    // dropped, and a header with no `do` yet gets an empty block, so the
    // buffer parses.
    auto makeStubSnippets(const Document& document, size_t cursor, const MakeSite& site)
        -> std::vector<Snippet> {
        const auto& text = document.text;
        cursor = std::min(cursor, text.size());
        auto wordStart = cursor;
        while (wordStart > 0 && (std::isalnum(static_cast<unsigned char>(text[wordStart - 1])) ||
                                 text[wordStart - 1] == '_')) {
            --wordStart;
        }
        auto probe = text;
        probe.replace(wordStart, cursor - wordStart, site.header ? "do\nend" : "");
        auto checked = checkAsDocument(document, document.path, probe);
        if (!checked) {
            return {};
        }
        for (const auto& [make, owed] : checked->analyzer->checker().owedFunctions()) {
            if (!make || make->location.file != document.path ||
                make->location.startOffset != static_cast<int>(site.makeOffset)) {
                continue;
            }
            std::vector<Stub> stubs;
            for (const auto& function : owed) {
                stubs.push_back({function.name, function.foul, function.params, function.result});
            }
            return stubSnippets(text, cursor, site, stubs);
        }
        return {};
    }

    // Member completion at `position` when it follows `receiver.`: the
    // checker's own answer (Analyzer::memberCompletions) for the receiver's
    // type where it is written. Nothing is matched by name: a function is
    // offered exactly when a check of the call there would accept it, so an
    // out-of-scope module's function (`"s".sha256` without `using Digest`)
    // and another link's members (`layer.biases.` offering Layer's fields)
    // are not. Empty when the position is not after a value's dot.
    auto memberCompletionsAt(const Document& document, const ::lsp::Position& position)
        -> std::optional<::lsp::Array<::lsp::CompletionItem>> {
        const auto& text = document.text;
        size_t lineStart = 0;
        for (unsigned int line = 0; line < position.line; ++line) {
            const auto newline = text.find('\n', lineStart);
            if (newline == std::string::npos) {
                return std::nullopt;
            }
            lineStart = newline + 1;
        }
        const auto lineEndPosition = text.find('\n', lineStart);
        const auto lineEnd = lineEndPosition == std::string::npos ? text.size() : lineEndPosition;
        const auto cursor = byteOffsetForUtf16Column(text, lineStart, lineEnd, position.character);
        const auto receiver = scanDotReceiver(text, cursor);
        if (!receiver.valid) {
            return std::nullopt;
        }
        // A path of capitalized names is a namespace (`IO.`, `Web.Server.`).
        // Spaced as written: a chain may continue across lines.
        auto written = text.substr(receiver.start, receiver.dot - receiver.start);
        std::erase_if(written, [](char c) { return std::isspace(static_cast<unsigned char>(c)); });
        const bool namespacePath =
            !written.empty() && kex::startsUppercase(written) &&
            std::all_of(
                written.begin(), written.end(),
                [](char c) {
                    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.';
                }) &&
            [&] {
                for (size_t at = 0; at < written.size(); ++at) {
                    if ((at == 0 || written[at - 1] == '.') &&
                        !kex::startsUppercase(std::string_view(written).substr(at))) {
                        return false;
                    }
                }
                return true;
            }();
        if (namespacePath) {
            return std::nullopt;
        }
        auto typed = text.substr(receiver.dot + 1, cursor - receiver.dot - 1);
        typed.erase(0, typed.find_first_not_of(" \t\r\n"));
        if (typed.find_first_of(" \t\r\n") != std::string::npos) {
            typed.clear();
        }
        // `xs.push!|`: the bang rebinds the receiver; the name is `push`.
        if (!typed.empty() && typed.back() == '!') {
            typed.pop_back();
        }
        const auto withPrefix = [&](const std::vector<::lsp::CompletionItem>& all) {
            ::lsp::Array<::lsp::CompletionItem> items;
            for (const auto& item : all) {
                if (item.filterText.value_or(item.label).starts_with(typed)) {
                    items.push_back(item);
                }
            }
            return items;
        };
        auto checkedText = text;
        checkedText.erase(receiver.dot, cursor - receiver.dot);
        if (const auto& cached = document.memberAnswer; cached &&
                                                        cached->receiverStart == receiver.start &&
                                                        cached->checkedText == checkedText) {
            return withPrefix(cached->items);
        }

        const semantic::CompletionChecker check = [&](const std::string& file,
                                                      const std::string& source) {
            return checkAsDocument(document, file, source);
        };
        const auto checked =
            semantic::checkedReceiver(check, text, document.path, receiver, cursor);
        if (!checked) {
            return std::nullopt;
        }
        std::vector<::lsp::CompletionItem> all;
        if (checked->expression) {
            auto& analyzer = *checked->checked.analyzer;
            const auto receiverType = semantic::receiverTypeOf(analyzer, checked->expression);
            for (auto& member : analyzer.memberCompletions(receiverType, *checked->expression)) {
                const auto& signature = member.signature;
                const auto owner = !signature.makeModule.empty() ? signature.makeModule
                                                                 : signature.declaringModule;
                auto detail = member.field
                                  ? member.name + " : " + semantic::typeToString(member.result)
                                  : analyzer.checker().displaySignature(member.name, signature);
                // Labelled as the declaration reads: `foul slot later`.
                const auto label =
                    (member.declaredFoul && !member.field ? "foul " : std::string{}) +
                    (member.slot ? "slot " : "") + member.name;
                all.push_back(
                    ::lsp::CompletionItem{
                        .label = label,
                        .labelDetails =
                            ::lsp::CompletionItemLabelDetails{
                                .detail = " : " + semantic::typeToString(member.result),
                                .description = owner.empty() ? std::optional<::lsp::String>{}
                                                             : std::optional<::lsp::String>{owner},
                            },
                        .kind = member.field ? ::lsp::CompletionItemKind::Field
                                             : ::lsp::CompletionItemKind::Method,
                        .detail = std::move(detail),
                        .sortText = (member.field ? "0" : "1") + member.name,
                        .filterText = member.name,
                        .insertText = member.name,
                    });
            }
        }
        document.memberAnswer =
            Document::MemberAnswer{std::move(checkedText), receiver.start, std::move(all)};
        return withPrefix(document.memberAnswer->items);
    }

    // The names a bare word at `cursor` may complete to: the checker's answer
    // (Analyzer::bareCompletions) where the word starts, for the buffer as it
    // is. Null when the buffer could not be checked.
    // The expression a word at `line`:`column` of `path` is, or else the
    // nearest one before it: the scope there is the one the word is written in.
    static auto
    scopeAt(const semantic::CheckedSource& checked, const std::string& path, int line, int column)
        -> const ast::Expr* {
        const ast::Expr* at = nullptr;
        for (const auto& [expression, _] : checked.analyzer->checker().scopeNames()) {
            if (!expression || expression->location.file != path) {
                continue;
            }
            const auto& location = expression->location;
            if (location.line > line || (location.line == line && location.column > column)) {
                continue;
            }
            if (!at || location.line > at->location.line ||
                (location.line == at->location.line && location.column > at->location.column)) {
                at = expression;
            }
        }
        return at;
    }

    auto bareCompletionsAt(const Document& document, size_t cursor)
        -> std::optional<std::vector<std::string>> {
        const auto& text = document.text;
        size_t wordStart = std::min(cursor, text.size());
        while (wordStart > 0 && (std::isalnum(static_cast<unsigned char>(text[wordStart - 1])) ||
                                 text[wordStart - 1] == '_' || text[wordStart - 1] == '?' ||
                                 text[wordStart - 1] == '!')) {
            --wordStart;
        }
        auto checkedText = text;
        checkedText.erase(wordStart, cursor - wordStart);
        if (const auto& cached = document.bareAnswer;
            cached && cached->wordStart == wordStart && cached->checkedText == checkedText) {
            return cached->names;
        }

        auto checked = checkAsDocument(document, document.path, text);
        if (!checked) {
            return std::nullopt;
        }
        int line = 1;
        size_t lineStart = 0;
        for (size_t i = 0; i < wordStart; ++i) {
            if (text[i] == '\n') {
                ++line;
                lineStart = i + 1;
            }
        }
        const int column = static_cast<int>(wordStart - lineStart) + 1;
        const auto* at = scopeAt(*checked, document.path, line, column);
        if (!at) {
            return std::nullopt;
        }
        auto names = checked->analyzer->bareCompletions(*at);
        document.bareAnswer = Document::BareAnswer{std::move(checkedText), wordStart, names};
        return names;
    }

    void verifyInitialized() const {
        if (!m_initialized) {
            throw ::lsp::RequestError(
                ::lsp::MessageError::ServerNotInitialized,
                "Kex language server is not initialized");
        }
        if (m_cleanShutdown) {
            throw ::lsp::RequestError(
                ::lsp::MessageError::InvalidRequest, "Kex language server has shut down");
        }
    }

    void ensureReferenceIndex(std::string_view requestedName) {
        if ((m_referenceIndexReady && m_referenceIndexWord == requestedName) ||
            m_workspaceRoots.empty()) {
            return;
        }
        for (const auto& path : m_referenceIndexedPaths) {
            m_referenceDb.removeFile(path);
        }
        m_referenceIndexedPaths.clear();
        m_referenceProjectModules.clear();
        m_indexedCallReferences.clear();
        m_referenceIndexWord = std::string(requestedName);
        std::vector<std::string> moduleRoots;
        std::vector<std::pair<std::string, std::string>> sources;
        for (const auto& root : m_workspaceRoots) {
            moduleRoots.push_back(root);
            for (const auto* child : {"lib", "src"}) {
                const auto candidate = std::filesystem::path(root) / child;
                std::error_code error;
                if (std::filesystem::is_directory(candidate, error) && !error) {
                    moduleRoots.push_back(candidate.string());
                }
            }
        }
        for (const auto& root : m_configuredSourceRoots) {
            appendRoot(moduleRoots, root);
        }
        // The index answers `textDocument/references` across the workspace; a
        // reference living in a dependency is only findable if the dependency
        // resolves here too.
        for (const auto& root : m_workspaceRoots) {
            for (auto& dependency : teyDependencyRoots(root)) {
                appendRoot(moduleRoots, std::move(dependency));
            }
        }
        for (auto& root : standardLibraryModuleRoots()) {
            appendRoot(moduleRoots, std::move(root));
        }
        m_referenceDb.setModuleRoots(std::move(moduleRoots));

        const std::unordered_set<std::string> ignored{".git",        ".claude",    ".opencode",
                                                      "build",       "build-wasm", "node_modules",
                                                      "third_party", "Testing"};
        std::unordered_set<std::string> preindexedPaths;
        for (const auto& path : standardLibrarySourceFiles()) {
            preindexedPaths.insert(std::filesystem::path(path).lexically_normal().string());
        }
        for (const auto& path : preludeSourceFiles()) {
            preindexedPaths.insert(std::filesystem::path(path).lexically_normal().string());
        }
        for (const auto& root : m_workspaceRoots) {
            std::error_code error;
            std::filesystem::recursive_directory_iterator iterator(
                root, std::filesystem::directory_options::skip_permission_denied, error);
            const std::filesystem::recursive_directory_iterator end;
            while (!error && iterator != end) {
                const auto entry = *iterator;
                if (entry.is_directory(error) && ignored.count(entry.path().filename().string())) {
                    iterator.disable_recursion_pending();
                } else if (entry.is_regular_file(error) && entry.path().extension() == ".kex") {
                    if (preindexedPaths.count(entry.path().lexically_normal().string())) {
                        iterator.increment(error);
                        continue;
                    }
                    std::ifstream input(entry.path(), std::ios::binary);
                    if (input) {
                        std::string source(
                            (std::istreambuf_iterator<char>(input)),
                            std::istreambuf_iterator<char>());
                        const auto path = entry.path().string();
                        for (const auto& [_, open] : m_documents) {
                            if (open.path == path) {
                                source = open.text;
                                break;
                            }
                        }
                        auto containsIdentifier = [&] {
                            auto position = source.find(requestedName);
                            auto identifier = [](unsigned char c) {
                                return std::isalnum(c) || c == '_' || c == '?' || c == '!';
                            };
                            while (position != std::string::npos) {
                                const auto after = position + requestedName.size();
                                if ((position == 0 ||
                                     !identifier(
                                         static_cast<unsigned char>(source[position - 1]))) &&
                                    (after >= source.size() ||
                                     !identifier(static_cast<unsigned char>(source[after])))) {
                                    return true;
                                }
                                position = source.find(requestedName, position + 1);
                            }
                            return false;
                        };
                        if (!containsIdentifier()) {
                            iterator.increment(error);
                            continue;
                        }
                        sources.emplace_back(path, std::move(source));
                    }
                }
                iterator.increment(error);
            }
        }
        // Collect module declarations before their consumers so references
        // attach to the final indexed SymbolInfo rather than a transient
        // symbol loaded on demand by `using`.
        std::stable_sort(sources.begin(), sources.end(), [](const auto& left, const auto& right) {
            const bool leftModule = left.second.find("module ") != std::string::npos;
            const bool rightModule = right.second.find("module ") != std::string::npos;
            return leftModule != rightModule ? leftModule : left.first < right.first;
        });
        m_referenceIndexPartial = sources.size() > 64;
        if (sources.size() > 64) {
            sources.erase(
                std::remove_if(
                    sources.begin(), sources.end(),
                    [&](const auto& candidate) {
                        return std::none_of(
                            m_documents.begin(), m_documents.end(),
                            [&](const auto& open) { return open.second.path == candidate.first; });
                    }),
                sources.end());
        }
        const module::Resolver::Remembering resolutions;
        // Indexed and checked, then their references recorded together once
        // the modules they name are loaded too (resolveTogether, below).
        for (auto& [path, source] : sources) {
            m_referenceDb.updateFile(path, std::move(source));
            m_referenceIndexedPaths.push_back(path);
        }
        std::vector<std::unique_ptr<semantic::Analyzer>> analyses;
        std::vector<std::pair<std::string, const semantic::TypeChecker*>> checked;
        for (const auto& [path, _] : sources) {
            auto* state = m_referenceDb.fileState(path);
            if (!state) {
                continue;
            }
            // Checked as an open document is: with the project modules it
            // uses merged in. Checked alone, `Geo.area(2)` in main.kex named
            // an unknown module (geo.kex is another file), and the qualified
            // call was no reference to `area`, so a rename missed it.
            auto& retained =
                *m_referenceProjectModules.emplace_back(std::make_shared<ProjectModules>());
            mergeProjectModules(
                state->ast, path, projectModuleRoots(path), &m_interfaces, retained);
            auto& analyzer =
                *analyses.emplace_back(std::make_unique<semantic::Analyzer>(&m_interfaces));
            analyzer.setIndexesNames(true);
            analyzer.analyze(state->ast);
            checked.emplace_back(path, &analyzer.checker());
            for (const auto& module : analyzer.referencedModules()) {
                m_referenceDb.ensureModule(module);
            }
            for (const auto& [call, target] : analyzer.resolvedCalls()) {
                if (!call || target.sourceModule.empty()) {
                    continue;
                }
                for (const auto& [expression, _] : analyzer.selectedCallSignatures()) {
                    const auto* function =
                        expression ? std::get_if<ast::DotCall>(&expression->kind) : nullptr;
                    if (function != call) {
                        continue;
                    }
                    if (auto location =
                            callNameLocation(state->source, *expression, call->name, true)) {
                        m_indexedCallReferences.push_back({
                            target.sourceModule + "." + call->name,
                            *location,
                        });
                    }
                    break;
                }
            }
        }
        m_referenceDb.resolveTogether(checked);
        m_referenceIndexReady = true;
    }

    void update(const ::lsp::DocumentUri& uri, std::string text, int version) {
        const module::Resolver::Remembering resolutions;
        verifyInitialized();
        const auto key = uri.toString();
        auto path = uriPath(uri);
        auto& document = m_documents[key];
        auto previousReceiverTypes = std::move(document.localReceiverTypes);
        // A `.ket` template (any host extension: `.html.ket`, `.md.ket`, ...)
        // is not Kex source itself — feed the analyzer the synthetic Kex
        // `ket::translate` extracts from its `<% %>` holes instead, so the
        // rest of this pipeline needs no idea `.ket` exists (kexhq/kex#317).
        // `ketOriginalText` stays empty for an ordinary `.kex` document,
        // which is what every other read of it below treats as "not a ket
        // document".
        std::string ketOriginalText;
        std::vector<kex::lsp::ket::Segment> ketSegments;
        auto companions = specCompanions(path);
        if (path.size() >= 4 && path.compare(path.size() - 4, 4, ".ket") == 0) {
            auto translation = kex::lsp::ket::translate(text);
            // Checked where it is compiled (see templateHost): inside the
            // embedding module, reached by a `using` ahead of the synthetic
            // function — which shifts every segment by that line — or, for
            // a file that declares no module, with the file loaded beside it.
            if (const auto host = templateHost(path)) {
                if (host->module.empty()) {
                    companions = {host->file};
                } else {
                    const auto prelude = "using " + host->module + "\n";
                    translation.source.insert(0, prelude);
                    const auto shift = static_cast<int>(prelude.size());
                    for (auto& segment : translation.segments) {
                        segment.synStart += shift;
                        segment.synEnd += shift;
                    }
                }
            }
            ketOriginalText = std::move(text);
            ketSegments = std::move(translation.segments);
            text = std::move(translation.source);
        }
        document = {path, std::move(text), version};
        document.companions = companions;
        document.ketOriginalText = std::move(ketOriginalText);
        document.ketSegments = std::move(ketSegments);
        document.recoveredReceivers.clear();
        // Keep the last valid receiver types while the user is typing syntax
        // that temporarily cannot be parsed, most notably the trailing dot
        // that triggers member completion.
        document.localReceiverTypes = std::move(previousReceiverTypes);
        document.documentation = sourceDocumentation(document.text);
        m_db.setModuleRoots(documentModuleRoots(path));
        // Resolved once, by the checker (publishDiagnostics).
        m_db.updateFile(path, document.text, companions);
        // Once per parse, and only here: `updateFile` is what replaces the
        // file's AST, so this is the one place the merge cannot double up.
        if (auto* state = m_db.fileState(path)) {
            auto& retained = m_projectModules[path];
            retained = {};
            mergeProjectModules(
                state->ast, path, projectModuleRoots(path), &m_interfaces, retained);
        }
        m_referenceIndexReady = false;
        m_referenceIndexWord.clear();
        m_writtenViews.clear();
        publishDiagnostics(uri, document);
    }

    void publishDiagnostics(const ::lsp::DocumentUri& uri, Document& document) {
        auto* state = m_db.fileState(document.path);
        // What the parser and expansion found, then the one sema the build
        // runs: names (for this document), module rules, purity and types.
        std::vector<semantic::Diagnostic> diagnostics =
            state ? state->sourceDiagnostics : m_db.diagnosticsFor(document.path);
        // A used module's `main` (mergeProjectModules), at the `using` that
        // reached it.
        if (const auto modules = m_projectModules.find(document.path);
            state && modules != m_projectModules.end()) {
            diagnostics.insert(
                diagnostics.end(), modules->second.diagnostics.begin(),
                modules->second.diagnostics.end());
        }
        if (state) {
            semantic::Analyzer analyzer(&m_interfaces);
            std::vector<std::string> entryFiles{document.path};
            entryFiles.insert(
                entryFiles.end(), document.companions.begin(), document.companions.end());
            analyzer.setEntryFiles(std::move(entryFiles));
            analyzer.setMissingModuleIsError(false);
            analyzer.setIndexesNames(true);
            analyzer.setModuleLocator(
                [resolver = module::Resolver(documentModuleRoots(document.path))](
                    const std::string& module, const std::string& current) {
                    return resolver.resolve(module, current).has_value();
                });
            const bool analyzed = analyzer.analyze(state->ast);
            // Its symbols, the references to them and the names in scope, as
            // the checker resolved them: what navigation and completion read.
            m_db.setResolved(
                document.path, analyzer.nameIndex().symbols, analyzer.nameIndex().completionScopes);
            // The modules it names, indexed for navigation into their source
            // (their own names are not resolved: kexhq/kex#323).
            for (const auto& module : analyzer.referencedModules()) {
                m_db.ensureModule(module);
            }
            enrichFunctionSymbols(*state, analyzer);
            document.capabilityHints = capabilityHintsOf(state->ast, analyzer, document.path);
            enrichRecordSymbols(*state, analyzer);
            recordNavigation(document, analyzer, state->ast, analyzed);
            document.hoverEntries.clear();
            document.selectedCallEntries.clear();
            if (analyzed) {
                document.localReceiverTypes.clear();
                document.receiverSpans.clear();
            }
            // Of the expressions starting at one place, the receiver written
            // there is the innermost: `tree` in `"s" + tree.inOrder.to(String)`,
            // not the String chain that starts with it, nor the `+` recorded at
            // its right operand. The map's order decided it before.
            std::unordered_map<uint64_t, int> spanRanks;
            const auto recordSpan = [&](const ast::Expr& expression, std::string qualifier) {
                if (std::holds_alternative<ast::BinaryOp>(expression.kind)) {
                    return;
                }
                const int rank = std::holds_alternative<ast::DotCall>(expression.kind) ||
                                         std::holds_alternative<ast::FunctionCall>(expression.kind)
                                     ? 1
                                     : 0;
                const auto key = Document::receiverKey(
                    static_cast<unsigned int>(expression.location.line),
                    static_cast<unsigned int>(expression.location.column));
                const auto [held, fresh] = spanRanks.try_emplace(key, rank);
                if (!fresh && held->second < rank) {
                    return;
                }
                held->second = rank;
                document.receiverSpans.insert_or_assign(key, std::move(qualifier));
            };
            for (const auto& [expression, _] : analyzer.typeMap()) {
                if (!expression || expression->location.file != document.path) {
                    continue;
                }
                bool hasAssignmentTarget = false;
                if (const auto* assignment = std::get_if<ast::AssignExpr>(&expression->kind)) {
                    if (const auto target = analyzer.assignmentTargetTypeOf(expression)) {
                        hasAssignmentTarget = true;
                        if (auto qualifier = completionQualifierForType(target);
                            !qualifier.empty()) {
                            document.localReceiverTypes[assignment->name] = qualifier;
                            recordSpan(*expression, std::move(qualifier));
                        }
                        document.hoverEntries.push_back({
                            .line = static_cast<unsigned int>(expression->location.line),
                            .byteColumn = static_cast<unsigned int>(expression->location.column),
                            .byteLength = static_cast<unsigned int>(assignment->name.size()),
                            .detail = assignment->name + " : " + semantic::typeToString(target),
                            .completeDetail = true,
                        });
                    }
                }
                // Every expression that could be completed against, by where
                // it starts. Answering a member completion from this costs a
                // hash lookup; re-deriving it by re-analyzing the buffer cost
                // ~18ms a keystroke in a 900-line file.
                if (auto spanQualifier =
                        hasAssignmentTarget
                            ? std::string{}
                            : completionQualifierForType(analyzer.displayTypeOf(expression));
                    !spanQualifier.empty()) {
                    recordSpan(*expression, std::move(spanQualifier));
                }
                if (const auto* binding = std::get_if<ast::LetExpr>(&expression->kind);
                    binding && binding->pattern && binding->value) {
                    if (const auto* variable =
                            std::get_if<ast::VarPattern>(&binding->pattern->kind)) {
                        const auto bindingType = analyzer.displayTypeOf(binding->value.get());
                        if (bindingType &&
                            !std::holds_alternative<semantic::UnknownType>(bindingType->kind)) {
                            if (auto qualifier = completionQualifierForType(bindingType);
                                !qualifier.empty()) {
                                document.localReceiverTypes[variable->name] = std::move(qualifier);
                            }
                            semantic::Signature display;
                            display.name = variable->name;
                            display.result = semantic::undeterminedShown(bindingType);
                            document.hoverEntries.push_back({
                                .line = static_cast<unsigned int>(binding->pattern->location.line),
                                .byteColumn =
                                    static_cast<unsigned int>(binding->pattern->location.column),
                                .byteLength = static_cast<unsigned int>(variable->name.size()),
                                .detail = analyzer.displaySignature(variable->name, display) +
                                          capabilitiesLine([&] {
                                              const auto own =
                                                  analyzer.typeMap().find(binding->value.get());
                                              return own != analyzer.typeMap().end() ? own->second
                                                                                     : bindingType;
                                          }()),
                                .completeDetail = true,
                                // A `let` in a body binds a local: what it is
                                // is this, not a same-named declaration's
                                // (`let name` took Culture's prose).
                                .localBinding = true,
                            });
                        }
                    }
                    // The LetExpr itself has Unit type at the `let` keyword;
                    // that is not a useful hover target.
                    continue;
                }
                const auto type = analyzer.displayTypeOf(expression);
                if (!type || std::holds_alternative<semantic::UnknownType>(type->kind)) {
                    continue;
                }
                // An operator is recorded at its right operand: `"s" + tree` hovered
                // `tree` as the String the sum is.
                if (std::holds_alternative<ast::BinaryOp>(expression->kind)) {
                    continue;
                }
                if (const auto* identifier = std::get_if<ast::Identifier>(&expression->kind)) {
                    if (auto qualifier = completionQualifierForType(type); !qualifier.empty()) {
                        document.localReceiverTypes[identifier->name] = std::move(qualifier);
                    }
                }
                auto location = expression->location;
                auto length = identifierLengthAt(document.text, location);
                std::string detail = analyzer.displayTypeText(type).value_or("");
                bool completeDetail = false;
                if (const auto* identifier = std::get_if<ast::Identifier>(&expression->kind)) {
                    detail = identifier->name + " : " + detail;
                    completeDetail = true;
                }
                if (const auto* curry = std::get_if<ast::CurryExpr>(&expression->kind)) {
                    if (curry->nameLocation) {
                        location = *curry->nameLocation;
                    } else {
                        location.column +=
                            curry->isOperator
                                ? 2
                                : 1 + static_cast<int>(
                                          curry->module.empty() ? 0 : curry->module.size() + 1);
                    }
                    length = static_cast<unsigned int>(curry->name.size());
                    const auto displayName =
                        "~" + (curry->module.empty() ? std::string{} : curry->module + ".") +
                        curry->name;
                    if (const auto* function = std::get_if<semantic::FuncType>(&type->kind)) {
                        semantic::Signature signature;
                        signature.name = displayName;
                        signature.params = function->params;
                        signature.result = function->result;
                        detail = analyzer.displaySignature(displayName, signature);
                    } else {
                        detail = displayName + " : " + semantic::typeToString(type);
                    }
                    completeDetail = true;
                }
                if (const auto* dotCall = std::get_if<ast::DotCall>(&expression->kind);
                    dotCall && location.line > 0 && location.column > 0) {
                    size_t lineStart = 0;
                    for (int sourceLine = 1; sourceLine < location.line; ++sourceLine) {
                        const auto newline = document.text.find('\n', lineStart);
                        if (newline == std::string::npos) {
                            break;
                        }
                        lineStart = newline + 1;
                    }
                    const auto offset = lineStart + static_cast<size_t>(location.column - 1);
                    if (offset < document.text.size() && document.text[offset] == '@') {
                        ++location.column;
                        length = static_cast<unsigned int>(dotCall->name.size());
                        detail = "@" + dotCall->name + " : " + detail;
                        completeDetail = true;
                    }
                }
                detail += capabilitiesLine(type);
                if (!length) {
                    continue;
                }
                // A call of a function: its type is the answer, not the function.
                // A constructor's is the value it builds, which is what it shows.
                const auto callResult = [&](const ast::Expr* call) {
                    if (!std::holds_alternative<ast::FunctionCall>(call->kind)) {
                        return false;
                    }
                    const auto decided = analyzer.checker().decidedCalls().find(call);
                    return decided == analyzer.checker().decidedCalls().end() ||
                           decided->second.kind != semantic::CallKind::Constructor;
                };
                document.hoverEntries.push_back({
                    .line = static_cast<unsigned int>(location.line),
                    .byteColumn = static_cast<unsigned int>(location.column),
                    .byteLength = length,
                    .detail = std::move(detail),
                    .completeDetail = completeDetail,
                    .callResult = callResult(expression),
                });
            }
            // A name a pattern introduces is not an expression, so it has no
            // entry above. Hovering `b` in `Boxed(b)` answered nothing at all
            // until these were recorded.
            for (const auto& binding : analyzer.patternBindings()) {
                if (binding.location.file != document.path || !binding.type) {
                    continue;
                }
                // An unknown type is still a binding: skipped, `let name =
                // json["name"].or(x)` hovered as Weekday's `name`. `Any` is
                // what a value of unknown type is to the program.
                semantic::Signature display;
                display.name = binding.name;
                display.result = std::holds_alternative<semantic::UnknownType>(binding.type->kind)
                                     ? semantic::Type::named("Any")
                                     : semantic::undeterminedShown(binding.type);
                // The recorded position is the binding's own for a pattern,
                // but only an ANCHOR for a block parameter — `{ |x| … }` marks
                // the block, since a LambdaParam has no location. When the
                // anchor does not sit on the name, find it in the `|…|` list
                // that follows.
                auto line = static_cast<unsigned int>(binding.location.line);
                auto column = static_cast<unsigned int>(binding.location.column);
                if (auto offset = offsetOfLocation(document.text, binding.location);
                    offset != std::string::npos &&
                    document.text.compare(offset, binding.name.size(), binding.name) != 0) {
                    const auto lineEnd = document.text.find('\n', offset);
                    const auto limit =
                        lineEnd == std::string::npos ? document.text.size() : lineEnd;
                    const auto found = document.text.find(binding.name, offset);
                    if (found == std::string::npos || found >= limit) {
                        continue;
                    }
                    const auto position = locationOfOffset(document.text, found);
                    line = position.first;
                    column = position.second;
                }
                document.hoverEntries.push_back({
                    .line = line,
                    .byteColumn = column,
                    .byteLength = static_cast<unsigned int>(binding.name.size()),
                    .detail = analyzer.displaySignature(binding.name, display) +
                              capabilitiesLine(binding.type),
                    .completeDetail = true,
                    .localBinding = true,
                });
            }
            for (const auto& [expression, signature] : analyzer.selectedCallSignatures()) {
                if (!expression || expression->location.file != document.path) {
                    continue;
                }
                std::string name;
                bool function = false;
                if (const auto* call = std::get_if<ast::FunctionCall>(&expression->kind)) {
                    name = call->name;
                } else if (const auto* call = std::get_if<ast::DotCall>(&expression->kind)) {
                    name = call->name;
                    function = true;
                } else {
                    continue;
                }
                auto location = callNameLocation(document.text, *expression, name, function);
                if (!location) {
                    continue;
                }
                std::string documentationKey;
                if (const auto* dotCall = std::get_if<ast::DotCall>(&expression->kind)) {
                    if (auto resolved = analyzer.resolvedCalls().find(dotCall);
                        resolved != analyzer.resolvedCalls().end() &&
                        !resolved->second.sourceModule.empty()) {
                        documentationKey = resolved->second.sourceModule + "." + name;
                    }
                }
                if (documentationKey.empty()) {
                    if (const auto called = analyzer.checker().calledModules().find(expression);
                        called != analyzer.checker().calledModules().end() &&
                        !called->second.empty()) {
                        documentationKey = called->second + "." + name;
                    }
                }
                // The prelude's file-level functions are documented bare.
                if (const auto prelude = std::string(semantic::kFileLevelPreludeModule) + ".";
                    documentationKey.starts_with(prelude)) {
                    documentationKey.erase(0, prelude.size());
                }
                // An imported signature names no parameters; what the call
                // resolved to does.
                auto parameterNames = signature.paramNames;
                if (parameterNames.empty()) {
                    if (const auto* dotCall = std::get_if<ast::DotCall>(&expression->kind)) {
                        if (auto resolved = analyzer.resolvedCalls().find(dotCall);
                            resolved != analyzer.resolvedCalls().end()) {
                            parameterNames = resolved->second.paramNames;
                        }
                    }
                }
                auto shown = analyzer.checker().displayTypes(signature);
                // An unknown type says less than the documentation does.
                const auto known = [](const semantic::TypePtr& type) {
                    return type && !std::holds_alternative<semantic::UnknownType>(type->kind);
                };
                std::unordered_map<std::string, std::string> parameterTypes;
                if (parameterNames.size() <= shown.params.size()) {
                    // The receiver comes first and has no name here.
                    const auto receivers = shown.params.size() - parameterNames.size();
                    for (size_t i = 0; i < parameterNames.size(); ++i) {
                        if (known(signature.params[receivers + i])) {
                            parameterTypes.emplace(
                                parameterNames[i], std::move(shown.params[receivers + i]));
                        }
                    }
                }
                document.selectedCallEntries.push_back({
                    .line = static_cast<unsigned int>(location->line),
                    .byteColumn = static_cast<unsigned int>(location->column),
                    .byteLength = static_cast<unsigned int>(name.size()),
                    .detail = (signature.isFoul ? "foul " : "") +
                              analyzer.displaySignature(name, signature),
                    .documentationKey = std::move(documentationKey),
                    .declaredFile = std::string(signature.declaredAt.file),
                    .declaredLine = signature.declaredAt.line,
                    .completeDetail = true,
                    .parameterTypes = std::move(parameterTypes),
                    .resultType = known(signature.result) ? std::move(shown.result) : std::string{},
                });
            }
            diagnostics.insert(
                diagnostics.end(), analyzer.diagnostics().begin(), analyzer.diagnostics().end());
            const bool hasError =
                std::any_of(diagnostics.begin(), diagnostics.end(), [](const auto& item) {
                    return item.level == semantic::Diagnostic::Level::Error;
                });
            if (analyzed && !hasError) {
                auto validation = validation::validateTaggedLiterals(
                    state->ast, analyzer, documentModuleRoots(document.path));
                diagnostics.insert(
                    diagnostics.end(), std::make_move_iterator(validation.begin()),
                    std::make_move_iterator(validation.end()));
            }
        }

        ::lsp::Array<::lsp::Diagnostic> items;
        std::unordered_set<std::string> seen;
        for (const auto& diagnostic : diagnostics) {
            // Analysing this document also analyses the modules it imports,
            // and what is wrong THERE is reported with that file's own
            // location. Published here, it landed on this document at the
            // other file's line numbers — errors from a dependency scattered
            // over every file that used it, often past this file's last
            // line. Each file shows its own diagnostics when it is open.
            if (!belongsToDocument(diagnostic.location.file, document.path)) {
                continue;
            }
            const auto key = std::to_string(diagnostic.location.line) + ":" +
                             std::to_string(diagnostic.location.column) + ":" + diagnostic.message;
            if (!seen.insert(key).second) {
                continue;
            }
            // For a `.ket` document, every location below is in SYNTHETIC
            // coordinates (what the generated Kex the analyzer actually saw
            // looks like) — translate back to the template's own bytes, or
            // drop the diagnostic when it points at scaffolding with no
            // template text behind it (kexhq/kex#317). Identity, and
            // unreached, for an ordinary `.kex` document or a diagnostic
            // about some OTHER file.
            std::optional<SourceLocation> translatedLocation;
            std::optional<SourceLocation> translatedEndLocation;
            const bool isKetLocation =
                !document.ketOriginalText.empty() && diagnostic.location.file == document.path;
            if (isKetLocation) {
                translatedLocation = translateKetLocation(document, diagnostic.location);
                if (!translatedLocation) {
                    continue;
                }
                if (diagnostic.endLocation) {
                    translatedEndLocation = translateKetLocation(document, *diagnostic.endLocation);
                    if (!translatedEndLocation) {
                        translatedEndLocation = translatedLocation;
                    }
                }
            }
            const std::string* diagnosticSource =
                diagnostic.location.file == document.path
                    ? (isKetLocation ? &document.ketOriginalText : &document.text)
                    : nullptr;
            const SourceLocation& effectiveLocation =
                translatedLocation ? *translatedLocation : diagnostic.location;
            const SourceLocation* effectiveEndLocation =
                isKetLocation ? (translatedEndLocation ? &*translatedEndLocation : nullptr)
                              : (diagnostic.endLocation ? &*diagnostic.endLocation : nullptr);
            ::lsp::Diagnostic item{
                .range =
                    {
                        .start = protocolPosition(effectiveLocation, diagnosticSource),
                        .end = effectiveEndLocation
                                   ? protocolPosition(*effectiveEndLocation, diagnosticSource)
                                   : pointEnd(effectiveLocation, diagnosticSource),
                    },
                .message = diagnostic.message,
                .severity = diagnostic.level == semantic::Diagnostic::Level::Error
                                ? ::lsp::DiagnosticSeverity::Error
                                : ::lsp::DiagnosticSeverity::Warning,
                .source = "kex",
            };
            // The kind of problem, linked to its explanation (kexhq/kex#656).
            if (const auto id = diag::idOf(diagnostic.code); !id.empty()) {
                item.code = ::lsp::OneOf<int, ::lsp::String>{::lsp::String{id}};
                item.codeDescription =
                    ::lsp::CodeDescription{.href = ::lsp::Uri::parse(diag::urlOf(diagnostic.code))};
            }
            if (!diagnostic.notes.empty()) {
                ::lsp::Array<::lsp::DiagnosticRelatedInformation> related;
                for (const auto& note : diagnostic.notes) {
                    related.push_back({
                        .location =
                            {
                                .uri = ::lsp::Uri::fileUriFromPath(note.location.file),
                                .range =
                                    {
                                        .start = protocolPosition(note.location),
                                        .end = pointEnd(note.location),
                                    },
                            },
                        .message = note.message,
                    });
                }
                item.relatedInformation = std::move(related);
            }
            items.push_back(std::move(item));
        }
        m_handler.sendNotification<::lsp::notifications::TextDocument_PublishDiagnostics>({
            .uri = uri,
            .diagnostics = std::move(items),
            .version = document.version,
        });
    }

    auto usingCompletions(const Document& document, const WrittenUsingLine& written)
        -> ::lsp::Array<::lsp::CompletionItem> {
        ::lsp::Array<::lsp::CompletionItem> items;
        std::set<std::string> offered;
        const auto offer = [&](const std::string& name, const std::string& typed,
                               ::lsp::CompletionItemKind kind, std::string detail,
                               std::string inserted) {
            if (!name.starts_with(typed) || !offered.insert(name).second) {
                return;
            }
            items.push_back({
                .label = name,
                .kind = kind,
                .detail = std::move(detail),
                .filterText = name,
                .insertText = std::move(inserted),
            });
        };
        switch (written.part) {
            case WrittenUsingLine::Part::Module: {
                // The editor replaces the word after the last dot: a module
                // is offered as the rest of its name.
                const auto dot = written.module.rfind('.');
                const auto within =
                    dot == std::string::npos ? std::string{} : written.module.substr(0, dot + 1);
                const auto typed = written.module.substr(within.size());
                auto names = m_db.moduleNames();
                const auto declared =
                    module::modulesDeclaredUnder(projectModuleRoots(document.path));
                names.insert(names.end(), declared.begin(), declared.end());
                for (const auto& [name, _] : m_interfaces.modules) {
                    names.push_back(name);
                }
                std::ranges::sort(names);
                for (const auto& name : names) {
                    if (name != semantic::kFileLevelPreludeModule && name.starts_with(within) &&
                        name.size() > within.size()) {
                        const auto rest = name.substr(within.size());
                        offer(
                            rest, typed, ::lsp::CompletionItemKind::Module, "module " + name, rest);
                    }
                }
                break;
            }
            case WrittenUsingLine::Part::Names: {
                const auto module = m_db.ensureModule(written.module).value_or(written.module);
                for (const auto& name : written.written) {
                    offered.insert(name);
                }
                for (const auto* symbol : m_db.exportsOf(module)) {
                    const bool isFunction = symbol->kind == semantic::SymbolKind::Function;
                    offer(
                        symbol->name, written.typed,
                        isFunction ? ::lsp::CompletionItemKind::Function
                                   : ::lsp::CompletionItemKind::Struct,
                        symbol->detail.empty() ? module + "." + symbol->name : symbol->detail,
                        symbol->name);
                }
                break;
            }
            case WrittenUsingLine::Part::Option:
                offer(
                    "only", written.typed, ::lsp::CompletionItemKind::Keyword,
                    "only: [names] brings in just these", "only: [");
                offer(
                    "except", written.typed, ::lsp::CompletionItemKind::Keyword,
                    "except: [names] leaves these out", "except: [");
                offer(
                    "as", written.typed, ::lsp::CompletionItemKind::Keyword,
                    "as: Name calls the module by it", "as: ");
                break;
            case WrittenUsingLine::Part::Alias: break;
        }
        return items;
    }

    auto completions(::lsp::CompletionParams&& params)
        -> ::lsp::requests::TextDocument_Completion::Result {
        verifyInitialized();
        const auto key = params.textDocument.uri.toString();
        const auto found = m_documents.find(key);
        if (found == m_documents.end()) {
            return ::lsp::Array<::lsp::CompletionItem>{};
        }
        // A `.ket` template's positions arrive in the ORIGINAL file's
        // coordinates; everything below reads `document.text`, the
        // SYNTHETIC Kex the analyzer indexed (kexhq/kex#317). Translate
        // once, here. Unlike hover/diagnostics there is no position to
        // translate back afterward: a completion item never carries a
        // `.textEdit` here, so the client's own word-range replacement is
        // what inserts it, against the buffer it actually has open.
        if (!found->second.ketOriginalText.empty()) {
            auto synthetic = translateKetPositionToSynthetic(found->second, params.position);
            if (!synthetic) {
                return ::lsp::Array<::lsp::CompletionItem>{};
            }
            params.position = *synthetic;
        }
        const auto prefix =
            completionPrefix(found->second.text, params.position.line, params.position.character);

        // Inside an atom — `:ok`, or `:b@localhost` just after its `@`, which
        // is a trigger character for `@field` — nothing can be completed: an
        // atom names itself. Offering identifiers there turned typing a node
        // name into a popup.
        if (insideAtomLiteral(
                found->second.text, params.position.line, params.position.character)) {
            return ::lsp::Array<::lsp::CompletionItem>{};
        }

        if (auto written =
                usingLineAt(found->second.text, params.position.line, params.position.character)) {
            return usingCompletions(found->second, *written);
        }
        // Only a `using` is completed after a space.
        if (params.context && params.context->triggerCharacter == " ") {
            return ::lsp::Array<::lsp::CompletionItem>{};
        }

        if (auto target = withTargetPrefix(
                found->second.text, params.position.line, params.position.character)) {
            return capabilityCompletions(m_db, m_interfaces, found->second.path, *target);
        }

        // After `receiver.`, what the checker accepts on the receiver's type
        // there. A module or type path (`IO.`, `Web.Server.`) names a
        // namespace, not a value, and is completed from its declarations
        // below.
        if (auto members = memberCompletionsAt(found->second, params.position)) {
            return std::move(*members);
        }

        // Inside a typed record literal only fields are legal. Generic lexical
        // completion here floods `New { ... }` with every function, module and
        // trait in scope, even though none can be written as a record key.
        // Recover the unmatched opening brace directly so this also works
        // while the literal is deliberately incomplete.
        {
            const auto& text = found->second.text;
            size_t lineStart = 0;
            for (unsigned int line = 0; line < params.position.line; ++line) {
                const auto newline = text.find('\n', lineStart);
                if (newline == std::string::npos) {
                    break;
                }
                lineStart = newline + 1;
            }
            const auto lineEndPosition = text.find('\n', lineStart);
            const auto lineEnd =
                lineEndPosition == std::string::npos ? text.size() : lineEndPosition;
            const auto cursor =
                byteOffsetForUtf16Column(text, lineStart, lineEnd, params.position.character);
            // A Server<State> slot call has one compiler-owned named option,
            // `within:`. Once all positional parameters are present, global
            // lexical completion is pure noise (`counter.shutdown(|)` used to
            // offer Assert, Bits, after, ...).
            size_t parenDepth = 0;
            size_t callOpen = std::string::npos;
            for (size_t i = cursor; i > 0; --i) {
                if (text[i - 1] == ')') {
                    ++parenDepth;
                } else if (text[i - 1] == '(') {
                    if (parenDepth) {
                        --parenDepth;
                    } else {
                        callOpen = i - 1;
                        break;
                    }
                }
            }
            if (callOpen != std::string::npos) {
                size_t functionEnd = callOpen;
                while (functionEnd &&
                       std::isspace(static_cast<unsigned char>(text[functionEnd - 1]))) {
                    --functionEnd;
                }
                size_t functionStart = functionEnd;
                while (functionStart &&
                       (std::isalnum(static_cast<unsigned char>(text[functionStart - 1])) ||
                        text[functionStart - 1] == '_' || text[functionStart - 1] == '?')) {
                    --functionStart;
                }
                if (functionStart > 0 && text[functionStart - 1] == '.') {
                    size_t receiverEnd = functionStart - 1;
                    size_t receiverStart = receiverEnd;
                    while (receiverStart &&
                           (std::isalnum(static_cast<unsigned char>(text[receiverStart - 1])) ||
                            text[receiverStart - 1] == '_')) {
                        --receiverStart;
                    }
                    const auto receiver = text.substr(receiverStart, receiverEnd - receiverStart);
                    if (auto known = found->second.localReceiverTypes.find(receiver);
                        known != found->second.localReceiverTypes.end() &&
                        known->second.rfind("Server<", 0) == 0 && known->second.ends_with('>')) {
                        const auto state = known->second.substr(7, known->second.size() - 8);
                        const auto function =
                            text.substr(functionStart, functionEnd - functionStart);
                        if (const auto* slot = m_db.receiverSymbol(state, function);
                            slot && slot->isServingSlot) {
                            const auto supplied = text.substr(callOpen + 1, cursor - callOpen - 1);
                            const auto commas = static_cast<size_t>(
                                std::count(supplied.begin(), supplied.end(), ','));
                            const bool empty =
                                std::all_of(supplied.begin(), supplied.end(), [](char c) {
                                    return std::isspace(static_cast<unsigned char>(c));
                                });
                            const bool positionalComplete =
                                (empty && slot->params.empty()) ||
                                (!slot->params.empty() && commas >= slot->params.size());
                            if (positionalComplete) {
                                ::lsp::Array<::lsp::CompletionItem> options;
                                if (supplied.find("within:") == std::string::npos) {
                                    options.push_back({
                                        .label = "within",
                                        .kind = ::lsp::CompletionItemKind::Property,
                                        .detail = "within : Integer (milliseconds)",
                                        .filterText = "within",
                                        .insertText = "within: ",
                                    });
                                }
                                return options;
                            }
                        }
                    }
                }
            }
            size_t atName = cursor;
            while (atName > lineStart &&
                   (std::isalnum(static_cast<unsigned char>(text[atName - 1])) ||
                    text[atName - 1] == '_')) {
                --atName;
            }
            if (atName > 0 && text[atName - 1] == '@') {
                std::string receiver;
                // The `make` block the cursor is in, from the parsed program: the
                // last one starting before it. `localReceiverTypes` holds one
                // `new` for the whole file, so `@` in `make Vector` offered the
                // fields of a `make Config` further down (`make fuzz-lsp`).
                if (const auto* parsed = m_db.fileState(found->second.path)) {
                    int nearest = 0;
                    const auto cursorLine = static_cast<int>(params.position.line + 1);
                    for (const auto& item : parsed->ast.items) {
                        if (const auto* make = std::get_if<std::unique_ptr<ast::MakeDef>>(&item);
                            make && *make && (*make)->location.line <= cursorLine &&
                            (*make)->location.line > nearest) {
                            if (const auto target = writtenMakeTarget((*make)->target)) {
                                receiver = target->dotted();
                                nearest = (*make)->location.line;
                            }
                        }
                    }
                }
                if (receiver.empty()) {
                    if (auto known = found->second.localReceiverTypes.find("new");
                        known != found->second.localReceiverTypes.end()) {
                        receiver = known->second;
                    }
                }
                if (receiver.empty()) {
                    if (auto known = found->second.localReceiverTypes.find("this");
                        known != found->second.localReceiverTypes.end()) {
                        receiver = known->second;
                    }
                }
                // As with an incomplete New literal, syntax recovery may have
                // dropped implicit bindings. The nearest make/serving header
                // still gives the receiver type.
                if (receiver.empty()) {
                    const auto make = text.rfind("make ", cursor);
                    const auto serving = text.rfind("serving ", cursor);
                    const auto header = make == std::string::npos      ? serving
                                        : serving == std::string::npos ? make
                                                                       : std::max(make, serving);
                    if (header != std::string::npos) {
                        size_t type = header + (header == make ? 5 : 8);
                        while (type < cursor &&
                               std::isspace(static_cast<unsigned char>(text[type]))) {
                            ++type;
                        }
                        size_t end = type;
                        while (end < cursor &&
                               (std::isalnum(static_cast<unsigned char>(text[end])) ||
                                text[end] == '_' || text[end] == '.')) {
                            ++end;
                        }
                        receiver = text.substr(type, end - type);
                    }
                }
                if (const auto* declaration = m_db.findSymbol(receiver, found->second.path);
                    declaration && declaration->kind == semantic::SymbolKind::Record) {
                    const auto typed = text.substr(atName, cursor - atName);
                    ::lsp::Array<::lsp::CompletionItem> fields;
                    for (const auto& [name, type] : declaration->fields) {
                        if (name.rfind(typed, 0) != 0) {
                            continue;
                        }
                        fields.push_back({
                            .label = name,
                            .kind = ::lsp::CompletionItemKind::Field,
                            .detail = "@" + name + " : " + type,
                            .filterText = name,
                            .insertText = name,
                        });
                    }
                    return fields;
                }
            }
            size_t depth = 0;
            size_t brace = std::string::npos;
            for (size_t i = cursor; i > 0; --i) {
                if (text[i - 1] == '}') {
                    ++depth;
                } else if (text[i - 1] == '{') {
                    if (depth) {
                        --depth;
                    } else {
                        brace = i - 1;
                        break;
                    }
                }
            }
            // Only a KEY position takes a field name: the word being typed
            // follows the brace or a comma. In a value — `title: env.|` —
            // the literal is irrelevant and ordinary completion applies;
            // offering the record's own fields there hid every function of
            // the receiver being completed.
            bool keyPosition = false;
            {
                size_t before = atName;
                while (before > 0 && std::isspace(static_cast<unsigned char>(text[before - 1]))) {
                    --before;
                }
                keyPosition = before > 0 && (text[before - 1] == '{' || text[before - 1] == ',');
            }
            if (brace != std::string::npos && keyPosition) {
                const auto written = text.substr(brace + 1, cursor - brace - 1);
                size_t end = brace;
                while (end && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
                    --end;
                }
                size_t start = end;
                while (start && (std::isalnum(static_cast<unsigned char>(text[start - 1])) ||
                                 text[start - 1] == '_' || text[start - 1] == '.')) {
                    --start;
                }
                auto record = text.substr(start, end - start);
                if (record == "New" || record == "new" || record == "This" || record == "this") {
                    const auto binding = record == "New" || record == "new" ? "new" : "this";
                    if (auto known = found->second.localReceiverTypes.find(binding);
                        known != found->second.localReceiverTypes.end()) {
                        record = known->second;
                    }
                    // An incomplete literal may prevent the fresh analysis
                    // from retaining implicit bindings. The surrounding
                    // make/serving header still states the same type plainly.
                    if (record == "New" || record == "new" || record == "This" ||
                        record == "this") {
                        const auto make = text.rfind("make ", brace);
                        const auto serving = text.rfind("serving ", brace);
                        const auto header = make == std::string::npos ? serving
                                            : serving == std::string::npos
                                                ? make
                                                : std::max(make, serving);
                        if (header != std::string::npos) {
                            size_t type = header + (header == make ? 5 : 8);
                            while (type < brace &&
                                   std::isspace(static_cast<unsigned char>(text[type]))) {
                                ++type;
                            }
                            size_t typeEnd = type;
                            while (typeEnd < brace &&
                                   (std::isalnum(static_cast<unsigned char>(text[typeEnd])) ||
                                    text[typeEnd] == '_' || text[typeEnd] == '.')) {
                                ++typeEnd;
                            }
                            if (typeEnd > type) {
                                record = text.substr(type, typeEnd - type);
                            }
                        }
                    }
                }
                if (!record.empty() && kex::startsUppercase(record)) {
                    if (const auto* declaration = m_db.findSymbol(record, found->second.path);
                        declaration && declaration->kind == semantic::SymbolKind::Record) {
                        ::lsp::Array<::lsp::CompletionItem> fields;
                        for (const auto& [name, type] : declaration->fields) {
                            if (written.find(name + ":") != std::string::npos) {
                                continue;
                            }
                            fields.push_back({
                                .label = name,
                                .kind = ::lsp::CompletionItemKind::Field,
                                .detail = name + " : " + type,
                                .filterText = name,
                                .insertText = name + ": ",
                            });
                        }
                        return fields;
                    }
                }
            }
        }
        auto query = resolveCompletionQuery(prefix.c_str(), 0, prefix.c_str());

        // Ask the analyzer what the receiver actually is, before falling back
        // to the text heuristic `resolveCompletionQuery` inherited from the
        // REPL. That heuristic reads one line and stops at `)`, so it answers
        // `.g` for `makeBox(3).g` and for a chain continued on the next line,
        // and answers `List` for `[c][0]` — the type of the wrong expression.
        bool resolvedByAnalyzer = false;
        {
            const auto& text = found->second.text;
            size_t lineStart = 0;
            bool haveLine = true;
            for (unsigned int current = 0; current < params.position.line; ++current) {
                const auto newline = text.find('\n', lineStart);
                if (newline == std::string::npos) {
                    haveLine = false;
                    break;
                }
                lineStart = newline + 1;
            }
            if (haveLine) {
                const auto lineEndPosition = text.find('\n', lineStart);
                const auto lineEnd =
                    lineEndPosition == std::string::npos ? text.size() : lineEndPosition;
                const auto cursor =
                    byteOffsetForUtf16Column(text, lineStart, lineEnd, params.position.character);
                const auto receiver = scanDotReceiver(text, cursor);
                // A module path is completed from the module the checker
                // resolved its first name to: `URL.` under `using URI` is
                // `URI.URL`, which no spelling of `URL` finds.
                if (receiver.valid) {
                    auto written = text.substr(receiver.start, receiver.dot - receiver.start);
                    std::erase_if(written, [](char c) {
                        return std::isspace(static_cast<unsigned char>(c));
                    });
                    const auto startLine = static_cast<unsigned int>(
                        1 + std::count(
                                text.begin(),
                                text.begin() + static_cast<std::ptrdiff_t>(receiver.start), '\n'));
                    const auto startLineBegin =
                        text.rfind('\n', receiver.start == 0 ? 0 : receiver.start - 1);
                    const auto startColumn = static_cast<unsigned int>(
                        receiver.start -
                        (startLineBegin == std::string::npos || receiver.start == 0
                             ? 0
                             : startLineBegin + 1) +
                        1);
                    const auto module = found->second.moduleReferences.find(
                        Document::receiverKey(startLine, startColumn));
                    const bool modulePath = module != found->second.moduleReferences.end() &&
                                            kex::startsUppercase(written);
                    const auto asModulePath = [&] {
                        const auto firstEnd = std::min(written.find('.'), written.size());
                        const auto resolved = module->second + written.substr(firstEnd);
                        query.dbQuery = resolved + "." +
                                        text.substr(receiver.dot + 1, cursor - receiver.dot - 1);
                        query.rewriteFrom = resolved;
                        query.rewriteTo = written;
                        resolvedByAnalyzer = true;
                    };
                    // A module's own name completes as the module. A path
                    // past it can reach a value (`Haversine.EARTH_RADIUS.`),
                    // which completes as the checker typed it; only an
                    // untyped path is a nested module (`Net.HTTP.`).
                    if (modulePath && written.find('.') == std::string::npos) {
                        asModulePath();
                    }
                    if (!resolvedByAnalyzer) {
                        if (auto qualifier = receiverQualifier(
                                found->second, receiver, cursor, &m_interfaces,
                                documentModuleRoots(found->second.path));
                            !qualifier.empty()) {
                            query.dbQuery =
                                qualifier + "." +
                                text.substr(receiver.dot + 1, cursor - receiver.dot - 1);
                            query.rewriteFrom = qualifier;
                            query.rewriteTo =
                                text.substr(receiver.start, receiver.dot - receiver.start);
                            resolvedByAnalyzer = true;
                        }
                    }
                    if (!resolvedByAnalyzer && modulePath) {
                        asModulePath();
                    }
                }
            }
        }

        if (const auto dot = prefix.find('.'); !resolvedByAnalyzer && dot != std::string::npos) {
            const auto receiver = prefix.substr(0, dot);
            auto inferredQualifier = [&]() -> std::string {
                if (auto inferred = found->second.localReceiverTypes.find(receiver);
                    inferred != found->second.localReceiverTypes.end()) {
                    return inferred->second;
                }
                size_t lineStart = 0;
                for (unsigned int current = 0; current < params.position.line; ++current) {
                    const auto newline = found->second.text.find('\n', lineStart);
                    if (newline == std::string::npos) {
                        break;
                    }
                    lineStart = newline + 1;
                }
                return sourceLocalReceiverQualifier(found->second.text, receiver, lineStart);
            }();
            if (inferredQualifier.empty() && prefix.ends_with('.')) {
                inferredQualifier = recoveredDotReceiverQualifier(
                    found->second.text, found->second.path, receiver, params.position.line,
                    params.position.character, &m_interfaces);
            }
            if (!inferredQualifier.empty()) {
                query.dbQuery = inferredQualifier + prefix.substr(dot);
                query.rewriteFrom = inferredQualifier;
                query.rewriteTo = receiver;
            }
        }
        // A bare name: what the checker says a use of one reaches here.
        std::optional<std::vector<std::string>> bare;
        if (query.dbQuery.find('.') == std::string::npos) {
            const auto& text = found->second.text;
            size_t lineStart = 0;
            for (unsigned int line = 0; line < params.position.line; ++line) {
                const auto newline = text.find('\n', lineStart);
                if (newline == std::string::npos) {
                    break;
                }
                lineStart = newline + 1;
            }
            const auto lineEndPosition = text.find('\n', lineStart);
            const auto lineEnd =
                lineEndPosition == std::string::npos ? text.size() : lineEndPosition;
            if (auto names = bareCompletionsAt(
                    found->second, byteOffsetForUtf16Column(
                                       text, lineStart, lineEnd, params.position.character))) {
                std::erase_if(*names, [&](const std::string& name) {
                    return !name.starts_with(query.dbQuery);
                });
                bare = std::move(names);
            }
        }
        auto matches =
            bare ? std::move(*bare)
                 : rewriteCompletions(
                       m_db.completionsAt(
                           found->second.path, params.position.line + 1,
                           completionByteColumn(
                               found->second.text, params.position.line, params.position.character),
                           query.dbQuery),
                       query.rewriteFrom, query.rewriteTo);
        ::lsp::Array<::lsp::CompletionItem> result;
        for (auto& match : matches) {
            const auto separator = match.rfind('.');
            auto leaf = match.substr(separator == std::string::npos ? 0 : separator + 1);
            std::vector<const semantic::ImportedFunction*> functions;
            const auto qualifier =
                separator == std::string::npos ? std::string{} : match.substr(0, separator);
            if (auto module = m_interfaces.modules.find(qualifier);
                !qualifier.empty() && module != m_interfaces.modules.end()) {
                if (auto exports = module->second.exports.find(leaf);
                    exports != module->second.exports.end()) {
                    for (const auto& function : exports->second) {
                        functions.push_back(&function);
                    }
                }
            } else if (auto receivers = m_interfaces.receiverFunctions.find(leaf);
                       receivers != m_interfaces.receiverFunctions.end()) {
                for (const auto& function : receivers->second) {
                    functions.push_back(&function);
                }
            }
            if (functions.empty() && qualifier.empty()) {
                for (const auto& [_, module] : m_interfaces.modules) {
                    if (!module.automaticImport) {
                        continue;
                    }
                    if (auto exports = module.exports.find(leaf); exports != module.exports.end()) {
                        for (const auto& function : exports->second) {
                            functions.push_back(&function);
                        }
                    }
                }
            }

            semantic::TypeChecker renderer(&m_interfaces);
            std::vector<std::string> signatures;
            for (const auto* function : functions) {
                auto rendered = renderer.displaySignature(leaf, function->signature);
                if (function->signature.isFoul) {
                    rendered = "foul " + rendered;
                }
                if (std::find(signatures.begin(), signatures.end(), rendered) == signatures.end()) {
                    signatures.push_back(std::move(rendered));
                }
            }
            std::string servingState;
            if (query.rewriteFrom.rfind("Server<", 0) == 0 && query.rewriteFrom.ends_with('>')) {
                servingState = query.rewriteFrom.substr(7, query.rewriteFrom.size() - 8);
            }
            const auto* localSymbol = servingState.empty()
                                          ? m_db.findSymbol(leaf, found->second.path)
                                          : m_db.receiverSymbol(servingState, leaf);
            std::string completionFieldType;
            if (servingState.empty() && !query.rewriteFrom.empty()) {
                if (const auto* record = m_db.findSymbol(query.rewriteFrom, found->second.path);
                    record && record->kind == semantic::SymbolKind::Record) {
                    completionFieldType = fieldTypeOf(*record, leaf);
                }
            }
            // A slot's local protocol declaration is authoritative. A global
            // or imported function sharing its short name must not supply the
            // completion signature (`counter.get` used to show String.get).
            if ((localSymbol && localSymbol->isServingSlot) || !completionFieldType.empty()) {
                functions.clear();
                signatures.clear();
            }
            if (!completionFieldType.empty()) {
                signatures.push_back(leaf + " : " + completionFieldType);
            }
            if (signatures.empty() && localSymbol && !localSymbol->detail.empty()) {
                std::istringstream details(localSymbol->detail);
                std::string signature;
                while (std::getline(details, signature)) {
                    if (!signature.empty()) {
                        signatures.push_back(signature);
                    }
                }
            }
            std::string signatureDetail;
            for (const auto& signature : signatures) {
                if (!signatureDetail.empty()) {
                    signatureDetail += '\n';
                }
                signatureDetail += signature;
            }
            std::optional<::lsp::CompletionItemLabelDetails> labelDetails;
            if (!signatures.empty()) {
                auto suffix = signatures.front();
                const bool foulSignature = suffix.rfind("foul ", 0) == 0;
                if (foulSignature) {
                    suffix.erase(0, 5);
                }
                if (suffix.rfind("slot ", 0) == 0) {
                    suffix.erase(0, 5);
                }
                const auto name = suffix.find(leaf + " :");
                if (name != std::string::npos) {
                    suffix.erase(name, leaf.size());
                }
                std::vector<std::string> parameterNames;
                if (!functions.empty()) {
                    parameterNames = functions.front()->paramNames;
                } else if (localSymbol) {
                    for (const auto& [name, _] : localSymbol->params) {
                        parameterNames.push_back(name);
                    }
                }
                if (parameterNames.empty()) {
                    if (auto names = m_standardParameterNames.find(leaf);
                        names != m_standardParameterNames.end() && !names->second.empty()) {
                        parameterNames = names->second.front();
                    }
                }
                if (!parameterNames.empty()) {
                    std::string names = "(";
                    for (size_t i = 0; i < parameterNames.size(); ++i) {
                        if (i) {
                            names += ", ";
                        }
                        names += parameterNames[i];
                    }
                    names += ")";
                    suffix = names + suffix;
                }
                if (signatures.size() > 1) {
                    suffix += " (+" + std::to_string(signatures.size() - 1) + " overloads)";
                }
                // VS Code renders labelDetails.detail directly after the label
                // with no spacing, so a suffix starting with a word runs into
                // it: `ParsedOptionsrecord ParsedOptions do`. Parameter lists
                // start with `(` and read correctly as they are.
                if (!suffix.empty() && suffix.front() != ' ' && suffix.front() != '(') {
                    suffix.insert(0, " ");
                }
                labelDetails = ::lsp::CompletionItemLabelDetails{
                    .detail = std::move(suffix),
                    .description = qualifier.empty() ? std::optional<::lsp::String>{}
                                                     : std::optional<::lsp::String>{qualifier},
                };
            }
            const bool foulCompletion =
                !signatures.empty() && signatures.front().rfind("foul ", 0) == 0;
            const bool slotCompletion = localSymbol && localSymbol->isServingSlot;
            const auto importedModule =
                qualifier.empty() ? m_interfaces.modules.find(leaf) : m_interfaces.modules.end();
            const bool capabilityCompletion =
                (localSymbol && localSymbol->kind == semantic::SymbolKind::Module &&
                 localSymbol->isCapability) ||
                (importedModule != m_interfaces.modules.end() &&
                 importedModule->second.isCapability);
            const bool traitCompletion =
                (localSymbol && localSymbol->kind == semantic::SymbolKind::Trait) ||
                std::any_of(
                    m_interfaces.traits.begin(), m_interfaces.traits.end(),
                    [&](const auto& trait) { return trait.name == leaf; });
            const bool moduleCompletion =
                (localSymbol && localSymbol->kind == semantic::SymbolKind::Module) ||
                importedModule != m_interfaces.modules.end();
            ::lsp::CompletionItem item{
                .label = slotCompletion ? (foulCompletion ? "foul slot " : "slot ") + leaf
                                        : (foulCompletion ? "foul " + leaf : leaf),
                .labelDetails = std::move(labelDetails),
                .kind = !completionFieldType.empty() ? ::lsp::CompletionItemKind::Field
                        : slotCompletion             ? ::lsp::CompletionItemKind::Event
                        : capabilityCompletion       ? ::lsp::CompletionItemKind::Struct
                        : traitCompletion            ? ::lsp::CompletionItemKind::Interface
                        : moduleCompletion           ? ::lsp::CompletionItemKind::Module
                        : !leaf.empty() && kex::startsUppercase(leaf)
                            ? ::lsp::CompletionItemKind::Class
                            : ::lsp::CompletionItemKind::Function,
                .detail = capabilityCompletion      ? "capability " + match
                          : traitCompletion         ? "trait " + match
                          : signatureDetail.empty() ? match
                                                    : signatureDetail,
                .filterText = leaf,
                .insertText = std::move(leaf),
            };
            const std::vector<std::string>* completionDocs = nullptr;
            const auto documentationName = leaf;
            if (completionFieldType.empty()) {
                if (auto docs = found->second.documentation.find(documentationName);
                    docs != found->second.documentation.end()) {
                    completionDocs = &docs->second;
                } else {
                    const auto standardName =
                        !qualifier.empty() && m_interfaces.modules.count(qualifier)
                            ? qualifier + "." + documentationName
                            : documentationName;
                    if (auto standard = m_standardDocumentation.find(standardName);
                        standard != m_standardDocumentation.end()) {
                        completionDocs = &standard->second;
                    }
                }
            }
            if (completionDocs) {
                std::string documentation;
                for (const auto& entry : *completionDocs) {
                    if (!documentation.empty()) {
                        documentation += "\n\n";
                    }
                    documentation += entry;
                }
                item.documentation =
                    ::lsp::OneOf<::lsp::String, ::lsp::MarkupContent>{::lsp::MarkupContent{
                        .kind = ::lsp::MarkupKind::Markdown,
                        .value = renderRdoc(std::move(documentation)),
                    }};
            }
            // Functions the RECEIVER'S OWN type declares come first. A client
            // sorts by sortText when it is set and alphabetically when it is
            // not, so `box.` used to open on whatever prelude function happened
            // to sort earliest rather than on `make Box`'s own functions.
            // `query.rewriteFrom` is the receiver type this completion
            // resolved to, and `qualifier` is where each match comes from.
            // The qualifier cannot answer this: rewriteCompletions has already
            // turned every match's `Box.` into the receiver text, so they all
            // look alike by then. `makeTarget` is the `make TypeName` a function
            // was declared in, which is exactly the question being asked.
            if (!query.rewriteFrom.empty() && localSymbol) {
                item.sortText =
                    (localSymbol->makeTarget == query.rewriteFrom ? "0" : "1") + item.label;
            } else if (!query.rewriteFrom.empty()) {
                item.sortText = "1" + item.label;
            }
            result.push_back(std::move(item));
        }
        // Whole constructs (`if … end`, `make … do … end`) where one can
        // start. Not in a `.ket` hole: its text is synthetic Kex, whose
        // indentation is not the buffer's.
        if (m_snippetSupport && found->second.ketOriginalText.empty()) {
            const auto& text = found->second.text;
            size_t lineStart = 0;
            for (unsigned int line = 0; line < params.position.line; ++line) {
                const auto newline = text.find('\n', lineStart);
                if (newline == std::string::npos) {
                    lineStart = text.size();
                    break;
                }
                lineStart = newline + 1;
            }
            const auto lineEnd = std::min(text.find('\n', lineStart), text.size());
            const auto cursor =
                byteOffsetForUtf16Column(text, lineStart, lineEnd, params.position.character);
            const auto matchSite = matchSiteAt(text, cursor);
            const auto makeSite = makeSiteAt(text, cursor);
            // `xs.each d`: name the block's parameters for what `each` passes.
            std::vector<std::string> blockParameters;
            if (!matchSite && !makeSite &&
                snippetContextAt(text, cursor) == SnippetContext::BlockArgument) {
                blockParameters = blockParameterTypesAt(found->second, cursor);
            }
            auto snippets = snippetCompletions(text, cursor, blockParameters);
            if (const auto& site = matchSite) {
                auto arms = matchArmSnippets(found->second, cursor, *site);
                snippets.insert(
                    snippets.begin(), std::make_move_iterator(arms.begin()),
                    std::make_move_iterator(arms.end()));
            }
            if (const auto& site = makeSite) {
                auto stubs = makeStubSnippets(found->second, cursor, *site);
                snippets.insert(
                    snippets.begin(), std::make_move_iterator(stubs.begin()),
                    std::make_move_iterator(stubs.end()));
            }
            // The cursor line's indentation, which the client adds to each
            // later line itself (InsertTextMode::AdjustIndentation, the
            // default). It also turns each tab into its own indentation
            // setting, so a body says one step inward with a tab.
            const auto base = lineIndentation(text, cursor);
            for (auto& snippet : snippets) {
                ::lsp::CompletionItem item{
                    .label = std::move(snippet.label),
                    .kind = ::lsp::CompletionItemKind::Snippet,
                    .detail = std::move(snippet.detail),
                    .filterText = std::move(snippet.filterText),
                    .insertTextFormat = ::lsp::InsertTextFormat::Snippet,
                };
                if (!snippet.fromLineStart && !base.empty()) {
                    // Lines relative to the cursor's: the client indents them.
                    const auto indented = "\n" + base;
                    for (auto at = snippet.body.find(indented); at != std::string::npos;
                         at = snippet.body.find(indented, at + 1)) {
                        snippet.body.erase(at + 1, base.size());
                    }
                }
                if (snippet.fromLineStart) {
                    // `elif` moves its line left: the edit takes the line
                    // from its start, not just the word.
                    item.textEdit = ::lsp::TextEdit{
                        .range = {{params.position.line, 0}, params.position},
                        .newText = std::move(snippet.body),
                    };
                } else {
                    item.insertText = std::move(snippet.body);
                }
                result.push_back(std::move(item));
            }
        }
        return result;
    }

    // The documentation of the function declared at `line` of `file`: a file
    // being edited as it now reads, any other (the standard library's) as it
    // was read the first time.
    auto documentationDeclaredAt(const std::string& file, int line) -> std::string {
        if (const auto* state = m_db.fileState(file)) {
            const auto docs = documentationByDeclaration(state->ast, state->source);
            const auto found = docs.find(line);
            return found == docs.end() ? std::string{} : found->second;
        }
        auto cached = m_declarationDocumentation.find(file);
        if (cached == m_declarationDocumentation.end()) {
            std::unordered_map<int, std::string> docs;
            if (std::ifstream input(file); input) {
                const std::string source(
                    (std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
                Lexer lexer(source, file);
                Parser parser(lexer.tokenizeAll(), file);
                const auto program = parser.parseProgram();
                docs = documentationByDeclaration(program, source);
            }
            cached = m_declarationDocumentation.emplace(file, std::move(docs)).first;
        }
        const auto found = cached->second.find(line);
        return found == cached->second.end() ? std::string{} : found->second;
    }

    auto hover(::lsp::HoverParams&& params) -> ::lsp::requests::TextDocument_Hover::Result {
        verifyInitialized();
        const auto key = params.textDocument.uri.toString();
        const auto found = m_documents.find(key);
        if (found == m_documents.end()) {
            return {};
        }
        const auto& document = found->second;
        // A `.ket` template's positions arrive in the ORIGINAL file's
        // coordinates; everything below reads `document.text`, which is the
        // SYNTHETIC Kex the analyzer indexed (kexhq/kex#317). Translate once,
        // here, so the rest of this function needs no idea `.ket` exists.
        if (!document.ketOriginalText.empty()) {
            auto synthetic = translateKetPositionToSynthetic(document, params.position);
            if (!synthetic) {
                return {};
            }
            params.position = *synthetic;
        }
        const auto word = wordAt(document.text, params.position.line, params.position.character);
        if (word.text.empty()) {
            return {};
        }
        // `xs.push!(v)` is the mutating form of `push`, produced by the
        // language rather than declared anywhere: no symbol, no signature and
        // no documentation is ever registered under `push!`, so every lookup
        // below has to ask about the base name. The bang is kept for display.
        std::string lookupName = word.text;
        if (lookupName.size() > 1 && lookupName.back() == '!' &&
            !m_db.findSymbol(lookupName, document.path)) {
            lookupName.pop_back();
        }
        const auto moduleQualifier =
            moduleQualifierBeforeWord(document.text, params.position.line, word.byteColumn);

        const semantic::SymbolInfo* symbol =
            m_db.symbolAt(document.path, params.position.line + 1, word.byteColumn);
        const bool resolvedSymbolAtPosition = symbol != nullptr;
        size_t hoverLineStart = 0;
        for (unsigned int current = 0; current < params.position.line; ++current) {
            const auto newline = document.text.find('\n', hoverLineStart);
            if (newline == std::string::npos) {
                break;
            }
            hoverLineStart = newline + 1;
        }
        const auto hoverWordOffset = hoverLineStart + word.byteColumn - 1;
        std::string replyContractDetail;
        std::string replyContractDocumentation;
        // A slot's `Reply<T>`: its payload, and the serving state its `new`
        // installs, as the checker resolved them. By text, the payload was the
        // bracketed spelling and the state the word after the nearest
        // `serving ` above; that is left for a buffer that does not check.
        std::optional<std::pair<std::string, std::string>> replyContract;
        if (lookupName == "Reply") {
            if (const auto checked = document.replyContracts.find(
                    Document::receiverKey(params.position.line + 1, word.byteColumn));
                checked != document.replyContracts.end()) {
                replyContract = checked->second;
            }
        }
        if (lookupName == "Reply" && !replyContract && !document.checked) {
            size_t open = hoverWordOffset + word.byteLength;
            while (open < document.text.size() &&
                   std::isspace(static_cast<unsigned char>(document.text[open]))) {
                ++open;
            }
            if (open < document.text.size() && document.text[open] == '<') {
                size_t depth = 1;
                size_t close = open + 1;
                for (; close < document.text.size() && depth; ++close) {
                    if (document.text[close] == '<') {
                        ++depth;
                    } else if (document.text[close] == '>') {
                        --depth;
                    }
                }
                if (!depth) {
                    const auto payload = document.text.substr(open + 1, close - open - 2);
                    std::string state = "State";
                    if (const auto serving = document.text.rfind("serving ", hoverWordOffset);
                        serving != std::string::npos) {
                        size_t start = serving + 8;
                        while (start < hoverWordOffset &&
                               std::isspace(static_cast<unsigned char>(document.text[start]))) {
                            ++start;
                        }
                        size_t end = start;
                        while (end < hoverWordOffset &&
                               (std::isalnum(static_cast<unsigned char>(document.text[end])) ||
                                document.text[end] == '_' || document.text[end] == '.')) {
                            ++end;
                        }
                        if (end > start) {
                            state = document.text.substr(start, end - start);
                        }
                    }
                    replyContract = std::pair{payload, state};
                }
            }
        }
        if (replyContract) {
            const auto& [payload, state] = *replyContract;
            (void)state;
            replyContractDetail = "type Reply<" + payload + "> = Answer(" + payload +
                                  ") | Deferred | Conclude(" + payload + ")";
            replyContractDocumentation =
                "`Answer(value)` answers the sender now. `Deferred` answers later, through "
                "`sender.reply(value)`. `Conclude(value)` answers and then stops the server. "
                "The slot's `new` becomes the next state either way.";
        }
        // A local, as the checker bound it: a use names its binding, and a binding
        // is its own. By name, a text search for the nearest definition before
        // the word stood in, which a shadowing `let` or a field of the same name
        // led astray.
        std::optional<SourceLocation> localDefinition;
        if (!resolvedSymbolAtPosition && moduleQualifier.empty()) {
            const auto at = Document::receiverKey(params.position.line + 1, word.byteColumn);
            if (const auto use = document.localDefinitions.find(at);
                use != document.localDefinitions.end()) {
                localDefinition =
                    SourceLocation{document.path, use->second.first, use->second.second};
            } else if (document.bindingSites.contains(at)) {
                localDefinition = SourceLocation{
                    document.path, static_cast<int>(params.position.line + 1),
                    static_cast<int>(word.byteColumn)};
            }
        }
        const bool lexicalReference = localDefinition.has_value();
        const bool symbolDefinitionAtPosition =
            symbol && symbol->definition.file == document.path &&
            symbol->definition.line == static_cast<int>(params.position.line + 1) &&
            word.byteColumn >= static_cast<uint32_t>(symbol->definition.column) &&
            word.byteColumn <
                static_cast<uint32_t>(symbol->definition.column) + symbol->name.size();
        if (!symbol && moduleQualifier.empty()) {
            symbol = m_db.findSymbol(lookupName, document.path);
        }
        // A slot's declaration: its own symbol at its name, or, on its `::>`
        // line, the slot of the `serving` block declaring it.
        const semantic::SymbolInfo* slotDeclarationSymbol = nullptr;
        if (resolvedSymbolAtPosition && symbolDefinitionAtPosition && symbol &&
            symbol->isServingSlot) {
            slotDeclarationSymbol = symbol;
        } else if (moduleQualifier.empty()) {
            if (const auto* state = m_db.fileState(document.path)) {
                if (const auto target = servingTargetDeclaring(
                        state->ast, static_cast<int>(params.position.line + 1), lookupName);
                    !target.empty()) {
                    if (const auto* slot = m_db.receiverSymbol(target, lookupName);
                        slot && slot->isServingSlot) {
                        slotDeclarationSymbol = slot;
                        symbol = slot;
                    }
                }
            }
        }
        // A source-recognized lexical binding always shadows global/module
        // symbols, even when inference could not produce a hover entry for
        // it. Returning no type is preferable to claiming that a lambda
        // parameter named `name` is the unrelated `Weekday.name` function.
        if (lexicalReference && !resolvedSymbolAtPosition) {
            symbol = nullptr;
        }

        std::string detail;
        std::string documentation;
        std::string selectedCallDetail;
        std::string thisTypeDetail;
        // `This` is a compiler-owned type placeholder whose meaning is the
        // target of the surrounding `make` block, as the checker resolved it
        // there. By position, it was the make target of a symbol declared on
        // the same line, which only a signature line has; that is left for a
        // buffer that does not check.
        if (lookupName == "This") {
            if (const auto resolved = document.typeReferences.find(
                    Document::receiverKey(params.position.line + 1, word.byteColumn));
                resolved != document.typeReferences.end()) {
                thisTypeDetail = "This : " + resolved->second;
            }
        }
        if (lookupName == "This" && thisTypeDetail.empty() && !document.checked) {
            if (const auto* state = m_db.fileState(document.path)) {
                for (const auto& candidate : state->symbols) {
                    if (!candidate.makeTarget.empty() &&
                        candidate.definition.line == static_cast<int>(params.position.line + 1)) {
                        thisTypeDetail = "This : " + candidate.makeTarget;
                        break;
                    }
                }
            }
        }
        // `using FS` names a MODULE, and nothing downstream knows that: the
        // symbol search resolved `FS` to whatever else carried the name and
        // hovering an import reported an unrelated declaration from the same
        // file. On a `using` line the word can only be a module.
        // Anything on a `using` line is part of a module path by
        // construction, qualified (`using Units.SI`) or not, so no lookup can
        // make it something else.
        const bool importLine = document.text.compare(hoverLineStart, 6, "using ") == 0;
        // A type written in an annotation, as the checker resolved it there:
        // the trait, capability or imported type it names is that one. By
        // name, the bare word was looked up, which a same-named declaration
        // elsewhere answered; that remains where no annotation is (the
        // names after `implement:`).
        std::string resolvedType;
        if (const auto identity = document.typeIdentities.find(
                Document::receiverKey(params.position.line + 1, word.byteColumn));
            identity != document.typeIdentities.end()) {
            resolvedType = identity->second;
        }
        const auto implemented = document.implementedTraits.find(
            Document::receiverKey(params.position.line + 1, word.byteColumn));
        if (implemented != document.implementedTraits.end()) {
            resolvedType = implemented->second;
        }
        semantic::TypeChecker traitLookup(&m_interfaces);
        const bool traitName =
            implemented != document.implementedTraits.end() ||
            traitLookup.isTrait(resolvedType.empty() ? lookupName : resolvedType) ||
            (symbol && symbol->kind == semantic::SymbolKind::Trait);
        const auto capabilityLookup = m_interfaces.modules.find(
            !resolvedType.empty()     ? resolvedType
            : moduleQualifier.empty() ? lookupName
                                      : moduleQualifier + "." + lookupName);
        const bool capabilityName =
            (symbol && symbol->kind == semantic::SymbolKind::Module && symbol->isCapability) ||
            (capabilityLookup != m_interfaces.modules.end() &&
             capabilityLookup->second.isCapability);
        const auto* importedAdt =
            !resolvedType.empty()     ? importedAdtNamed(m_interfaces, resolvedType)
            : moduleQualifier.empty() ? importedAdtNamed(m_interfaces, lookupName)
                                      : nullptr;
        const auto* constructorAdt = moduleQualifier.empty()
                                         ? importedAdtWithConstructor(m_interfaces, lookupName)
                                         : nullptr;
        const Document::HoverEntry* expressionHover = nullptr;
        const Document::HoverEntry* selectedCallHover = nullptr;
        const auto line = params.position.line + 1;
        for (const auto& entry : document.hoverEntries) {
            if (entry.line == line && word.byteColumn >= entry.byteColumn &&
                word.byteColumn < entry.byteColumn + entry.byteLength &&
                (!expressionHover || entry.completeDetail) &&
                !(expressionHover && expressionHover->localBinding)) {
                expressionHover = &entry;
                if (entry.localBinding) {
                    break;
                }
            }
        }
        for (const auto& entry : document.selectedCallEntries) {
            if (entry.line == line && word.byteColumn >= entry.byteColumn &&
                word.byteColumn < entry.byteColumn + entry.byteLength) {
                selectedCallHover = &entry;
                break;
            }
        }
        const bool primitiveTypeReference =
            semantic::isPrimitiveTypeName(word.text) &&
            (isTypeAnnotationPosition(document.text, params.position.line, word.byteColumn) ||
             !isNamespaceReceiverPosition(
                 document.text, params.position.line, word.byteColumn, word.byteLength));
        const bool typeReference =
            isTypeAnnotationPosition(document.text, params.position.line, word.byteColumn);
        const auto shorthandFieldType = atFieldType(
            document.text, params.position.line, word.byteColumn, word.text, m_db, document.path);
        // A field of the record the receiver actually has. Resolved through
        // the same analyzer-backed receiver lookup completion uses, so it
        // works for `b.size`, `makeBox(3).size`, and a match binding alike.
        std::string fieldDetail;
        // A field read, as the checker typed it. By name, the receiver was
        // scanned back from the dot and its record looked up by spelling;
        // that is left for a buffer that does not check yet (`user.na`).
        if (const auto read = document.fieldReadTypes.find(
                Document::receiverKey(params.position.line + 1, word.byteColumn));
            read != document.fieldReadTypes.end()) {
            fieldDetail = read->second;
        }
        if (fieldDetail.empty() && !document.checked && moduleQualifier.empty() && !importLine) {
            const auto wordEnd = hoverLineStart + word.byteColumn - 1 + word.byteLength;
            const auto receiver = scanDotReceiver(document.text, wordEnd);
            if (receiver.valid) {
                if (auto qualifier = receiverQualifier(
                        document, receiver, wordEnd, &m_interfaces,
                        documentModuleRoots(document.path));
                    !qualifier.empty()) {
                    if (const auto* record = m_db.findSymbol(qualifier, document.path);
                        record && record->kind == semantic::SymbolKind::Record) {
                        if (auto type = fieldTypeOf(*record, lookupName); !type.empty()) {
                            fieldDetail = word.text + " : " + type;
                        }
                    }
                }
            }
            // The receiver's own hover entry knows its type even where the
            // lookup above cannot ask the analyzer for it — a `.ket` hole,
            // whose analysis is of the generated Kex. Without it a field read
            // there hovered as whatever function shares the field's name
            // (`control.hint` as `function hint`, kexhq/kex#456).
            if (fieldDetail.empty() && receiver.valid && receiver.start >= hoverLineStart) {
                for (const auto& entry : document.hoverEntries) {
                    if (entry.line != params.position.line + 1 ||
                        entry.byteColumn != receiver.start - hoverLineStart + 1 ||
                        entry.byteColumn + entry.byteLength != receiver.dot - hoverLineStart + 1) {
                        continue;
                    }
                    const auto separator = entry.detail.rfind(" : ");
                    if (separator == std::string::npos) {
                        break;
                    }
                    auto typeName = entry.detail.substr(separator + 3);
                    if (const auto angle = typeName.find('<'); angle != std::string::npos) {
                        typeName.resize(angle);
                    }
                    // The record symbol is filed under its bare name; the
                    // entry may spell it qualified (`Views.FormField`).
                    const auto* record = m_db.findSymbol(typeName, document.path);
                    if ((!record || record->kind != semantic::SymbolKind::Record) &&
                        typeName.rfind('.') != std::string::npos) {
                        record = m_db.findSymbol(
                            typeName.substr(typeName.rfind('.') + 1), document.path);
                    }
                    if (record && record->kind == semantic::SymbolKind::Record) {
                        if (auto type = fieldTypeOf(*record, lookupName); !type.empty()) {
                            fieldDetail = word.text + " : " + type;
                        }
                    }
                    break;
                }
            }
        }

        // Documentation is looked up by BARE NAME, so a field must not take
        // it: `user.name` showed the right type and then OptionParser's prose
        // about `kex install`, because that module happens to export a `name`.
        const bool mapKey = isMapKeyPosition(
            document.text, params.position.line + 1, word.byteColumn, word.byteLength);
        const bool recordField = !fieldDetail.empty();
        const auto fieldDeclaration =
            mapKey ? std::string{}
                   : declaredFieldType(
                         document.text, params.position.line + 1, word.byteColumn, word.byteLength);
        const auto recordKey = document.recordKeys.find(
            Document::receiverKey(params.position.line + 1, word.byteColumn));
        if (recordKey != document.recordKeys.end()) {
            // A record literal's key, as the checker resolved it: the field of
            // the record constructed. By name, the record was the capitalised
            // word before the `{` and the field looked up in a symbol of that
            // name.
            detail = recordKey->second;
            symbol = nullptr;
        } else if (mapKey) {
            // In a RECORD literal the key is that record's field, so it has a
            // declared type; in a map literal it is genuinely an atom.
            detail.clear();
            if (const auto record =
                    literalRecordName(document.text, params.position.line + 1, word.byteColumn);
                !record.empty()) {
                if (const auto* declaration = m_db.findSymbol(record, document.path);
                    declaration && declaration->kind == semantic::SymbolKind::Record) {
                    if (auto type = fieldTypeOf(*declaration, word.text); !type.empty()) {
                        detail = word.text + " : " + type;
                    }
                }
            }
            if (detail.empty()) {
                detail = word.text + " : Atom";
            }
            symbol = nullptr;
        } else if (!fieldDeclaration.empty()) {
            detail = word.text + " : " + fieldDeclaration;
            symbol = nullptr;
        } else if (recordField) {
            detail = std::move(fieldDetail);
            symbol = nullptr;
        } else if (importLine) {
            // Hovering `FS` in `using FS` used to report an unrelated
            // declaration that happened to share the name — `type FilePath =
            // String` from the same file, or a `Feature` type — because the
            // branches below answer for values and types, and an import is
            // neither.
            detail = "module " +
                     (moduleQualifier.empty() ? word.text : moduleQualifier + "." + word.text);
            symbol = nullptr;
        } else if (!shorthandFieldType.empty()) {
            detail = "@" + word.text + " : " + shorthandFieldType;
            symbol = nullptr;
        } else if (!replyContractDetail.empty()) {
            detail = std::move(replyContractDetail);
            documentation = std::move(replyContractDocumentation);
            symbol = nullptr;
        } else if (slotDeclarationSymbol) {
            detail = slotDeclarationSymbol->detail.empty() ? "slot " + slotDeclarationSymbol->name
                                                           : slotDeclarationSymbol->detail;
            documentation.clear();
        } else if (!thisTypeDetail.empty()) {
            detail = std::move(thisTypeDetail);
            symbol = nullptr;
        } else if (document.typeLetters.contains(
                       Document::receiverKey(params.position.line + 1, word.byteColumn))) {
            detail = word.text;
            documentation = "A type parameter.";
            symbol = nullptr;
        } else if (primitiveTypeReference) {
            detail = "type " + word.text;
            if (traitName) {
                detail += "\ntrait " + word.text;
            }
            symbol = nullptr;
        } else if (capabilityName) {
            detail = "capability " +
                     (moduleQualifier.empty() ? word.text : moduleQualifier + "." + word.text);
        } else if (traitName && (moduleQualifier.empty() || !resolvedType.empty())) {
            detail = "trait " + (resolvedType.empty() ? word.text : resolvedType);
        } else if (
            symbol && symbol->kind == semantic::SymbolKind::Type &&
            (symbol->detail.rfind("type ", 0) == 0 ||
             symbol->detail.rfind("distinct type ", 0) == 0) &&
            (symbolDefinitionAtPosition || typeReference)) {
            detail = symbol->detail;
            if (const auto* definitionState =
                    m_db.fileState(std::string(symbol->definition.file))) {
                documentation = documentationBefore(*definitionState, symbol->definition);
            }
        } else if (
            symbol && symbol->kind == semantic::SymbolKind::Record &&
            symbol->detail.rfind("record ", 0) == 0) {
            detail = symbol->detail;
            if (const auto* definitionState =
                    m_db.fileState(std::string(symbol->definition.file))) {
                documentation = documentationBefore(*definitionState, symbol->definition);
            }
        } else if (importedAdt && typeReference) {
            detail = importedAdtDetail(*importedAdt);
        } else if (
            expressionHover && !expressionHover->callResult &&
            (expressionHover->completeDetail || (!selectedCallHover && moduleQualifier.empty()) ||
             (!word.text.empty() && kex::startsUppercase(word.text)))) {
            detail = expressionHover->completeDetail ? expressionHover->detail
                                                     : word.text + " : " + expressionHover->detail;
        } else if (symbol && resolvedSymbolAtPosition) {
            detail = symbol->detail;
            if (detail.empty() && symbol->type &&
                !std::holds_alternative<semantic::UnknownType>(symbol->type->kind)) {
                detail = symbol->name + " : " + semantic::typeToString(symbol->type);
            }
            detail += capabilitiesLine(symbol->type);
            if (const auto* definitionState =
                    m_db.fileState(std::string(symbol->definition.file))) {
                documentation = documentationBefore(*definitionState, symbol->definition);
            }
        } else if (constructorAdt) {
            detail = importedConstructorDetail(*constructorAdt, word.text);
        } else if (symbol) {
            detail = symbol->detail;
            if (detail.empty() && symbol->type &&
                !std::holds_alternative<semantic::UnknownType>(symbol->type->kind)) {
                detail = symbol->name + " : " + semantic::typeToString(symbol->type);
            }
            detail += capabilitiesLine(symbol->type);
            if (const auto* definitionState =
                    m_db.fileState(std::string(symbol->definition.file))) {
                documentation = documentationBefore(*definitionState, symbol->definition);
            }
        }

        if (detail.empty()) {
            if (constructorAdt) {
                detail = importedConstructorDetail(*constructorAdt, word.text);
            }
        }

        // A LOCAL binding shadows anything imported under the same name, so
        // its signatures are not an answer about this word. `let name =
        // json["name"].or(unknown)` hovered as `name : Weekday -> String`,
        // with OptionParser's prose about `kex install` attached, because a
        // module exports a `name` and the imported lookup ran first.
        if (detail.empty() && !lexicalReference) {
            std::vector<std::pair<semantic::Signature, bool>> importedSignatures;
            if (!moduleQualifier.empty()) {
                if (auto module = m_interfaces.modules.find(moduleQualifier);
                    module != m_interfaces.modules.end()) {
                    if (auto functions = module->second.exports.find(lookupName);
                        functions != module->second.exports.end()) {
                        for (const auto& function : functions->second) {
                            importedSignatures.emplace_back(
                                function.signature, function.signature.isFoul);
                        }
                    }
                }
            } else {
                // Modules this file opted into with `using`, as well as the
                // automatic ones. Without the former, hovering `meter` in
                // `100.meter` found nothing — `Units.SI` is opt-in, so its
                // exports were skipped and the reply fell through to the
                // bare string "function meter".
                // As the checker scoped the word: the `using`s in force where it is
                // written, a nested module's own included. By text, every `using`
                // line of the file; that is left for a buffer that does not check.
                auto opened = document.checked
                                  ? modulesInScope(
                                        document, static_cast<int>(params.position.line + 1),
                                        static_cast<int>(word.byteColumn))
                                  : documentImports(found->second.text);
                for (const auto& [moduleName, module] : m_interfaces.modules) {
                    if (!module.automaticImport && !opened.count(moduleName)) {
                        continue;
                    }
                    if (auto functions = module.exports.find(lookupName);
                        functions != module.exports.end()) {
                        for (const auto& function : functions->second) {
                            importedSignatures.emplace_back(
                                function.signature, function.signature.isFoul);
                        }
                    }
                }
                if (auto functions = m_interfaces.receiverFunctions.find(lookupName);
                    functions != m_interfaces.receiverFunctions.end()) {
                    for (const auto& function : functions->second) {
                        importedSignatures.emplace_back(
                            function.signature, function.signature.isFoul);
                    }
                }
            }
            semantic::TypeChecker renderer(&m_interfaces);
            std::unordered_set<std::string> rendered;
            for (const auto& [signature, isFoul] : importedSignatures) {
                auto lineDetail = renderer.displaySignature(lookupName, signature);
                if (isFoul) {
                    lineDetail = "foul " + lineDetail;
                }
                if (!rendered.insert(lineDetail).second) {
                    continue;
                }
                if (!detail.empty()) {
                    detail += '\n';
                }
                detail += std::move(lineDetail);
            }
            if (!importedSignatures.empty()) {
                const auto standardName =
                    moduleQualifier.empty() ? lookupName : moduleQualifier + "." + lookupName;
                if (auto docs = m_standardDocumentation.find(standardName);
                    docs != m_standardDocumentation.end()) {
                    for (const auto& entry : docs->second) {
                        if (documentation.find(entry) != std::string::npos) {
                            continue;
                        }
                        if (!documentation.empty()) {
                            documentation += "\n\n";
                        }
                        documentation += entry;
                    }
                }
            }
        }
        // Whether what is being shown came from a DECLARATION of this name
        // rather than from the type of the expression sitting here. A map
        // key, a local, a pattern binding: their type is the answer, but they
        // declare nothing, so documentation must not be attached by name — a
        // key called `name` was picking up OptionParser's prose about
        // `kex install`.
        bool detailFromExpression = false;
        // A name bound here is its binding, whatever a same-named stdlib
        // function says: `let name = ...` hovered with Culture's prose.
        // At a call, the expression's type is the call's result, not the
        // callee's: `f(x)` hovered as `f : Integer`, an overload that does not
        // exist. The function's own signature, or the checker's choice, answers.
        const bool callResultOnly = expressionHover && expressionHover->callResult;
        if ((detail.empty() && !callResultOnly) ||
            (expressionHover && expressionHover->localBinding)) {
            if (expressionHover) {
                detail = expressionHover->completeDetail
                             ? expressionHover->detail
                             : word.text + " : " + expressionHover->detail;
                detailFromExpression = true;
                // Anything gathered above belonged to a same-named DECLARATION
                // that this expression is not. The lookups run before the
                // answer is known, so the prose has to be dropped here rather
                // than skipped there.
                documentation.clear();
            }
        }
        // Nothing typed this occurrence — an identifier inside a string
        // interpolation (`"${name}"`) never reaches the type map at all — but
        // its local definition was found, and THAT was typed. Answer with what
        // the binding says rather than the bare word "function name".
        if (detail.empty() && localDefinition) {
            for (const auto& entry : document.hoverEntries) {
                if (entry.line == static_cast<unsigned int>(localDefinition->line) &&
                    entry.byteColumn == static_cast<unsigned int>(localDefinition->column)) {
                    detail = entry.completeDetail ? entry.detail : word.text + " : " + entry.detail;
                    break;
                }
            }
        }
        if (detail.empty() && symbol) {
            const char* kind = "symbol";
            if (symbol->kind == semantic::SymbolKind::Module) {
                kind = symbol->isCapability ? "capability" : "module";
            } else if (symbol->kind == semantic::SymbolKind::Type) {
                kind = "type";
            } else if (symbol->kind == semantic::SymbolKind::Trait) {
                kind = "trait";
            } else if (symbol->kind == semantic::SymbolKind::Record) {
                kind = "record";
            } else if (symbol->kind == semantic::SymbolKind::Function) {
                kind = "function";
            }
            detail = std::string(kind) + " " + symbol->name;
        }
        bool documentationDecided = false;
        if (selectedCallHover) {
            selectedCallDetail = selectedCallHover->detail;
            // The detail is signatures, each `[foul ][slot ]name : …`, and notes
            // on the function (`requires IO`, the chain under it): the notes
            // are about the one chosen, not other overloads of it.
            const auto signatureName = [](std::string_view line) {
                for (const std::string_view prefix : {"foul ", "slot "}) {
                    if (line.starts_with(prefix)) {
                        line.remove_prefix(prefix.size());
                    }
                }
                const auto colon = line.find(" : ");
                return colon == std::string_view::npos ? std::string_view{} : line.substr(0, colon);
            };
            const auto chosen = std::string(signatureName(selectedCallHover->detail));
            std::string remaining;
            std::string notes;
            std::istringstream existing(detail);
            std::string overload;
            while (std::getline(existing, overload)) {
                if (overload.empty() || overload == selectedCallHover->detail) {
                    continue;
                }
                auto& into =
                    !chosen.empty() && signatureName(overload) == chosen ? remaining : notes;
                if (!into.empty()) {
                    into += '\n';
                }
                into += overload;
            }
            if (!notes.empty() && selectedCallDetail.find(notes) == std::string::npos) {
                selectedCallDetail += "\n" + notes;
            }
            detail = std::move(remaining);
            // The function the checker chose is the one documented, where it
            // is declared: not a same-named one found by the name. `count` on
            // a list showed Bits.count's prose, filed first under `count`.
            if (selectedCallHover->declaredLine > 0) {
                documentationDecided = true;
                documentation = documentationDeclaredAt(
                    selectedCallHover->declaredFile, selectedCallHover->declaredLine);
            } else if (!selectedCallHover->documentationKey.empty()) {
                if (auto docs = m_standardDocumentation.find(selectedCallHover->documentationKey);
                    docs != m_standardDocumentation.end()) {
                    documentationDecided = true;
                    documentation.clear();
                    for (const auto& entry : docs->second) {
                        if (!documentation.empty()) {
                            documentation += "\n\n";
                        }
                        documentation += entry;
                    }
                }
            }
        }
        if (documentation.empty() && !documentationDecided && !recordField && !mapKey &&
            fieldDeclaration.empty() && !detailFromExpression) {
            if (auto docs = document.documentation.find(lookupName);
                docs != document.documentation.end()) {
                for (const auto& entry : docs->second) {
                    if (!documentation.empty()) {
                        documentation += "\n\n";
                    }
                    documentation += entry;
                }
            }
        }
        // A declaration of the program's own is not the standard library's
        // same-named one: `let add(a, b)` was shown with `Set.add`'s prose.
        const bool ownDeclaration = symbol && !symbol->definition.file.empty() &&
                                    inWorkspace(std::string(symbol->definition.file));
        if (documentation.empty() && !documentationDecided && !lexicalReference && !recordField &&
            !ownDeclaration && !mapKey && fieldDeclaration.empty() && !detailFromExpression) {
            const auto standardName =
                moduleQualifier.empty() ? lookupName : moduleQualifier + "." + lookupName;
            if (auto docs = m_standardDocumentation.find(standardName);
                docs != m_standardDocumentation.end()) {
                for (const auto& entry : docs->second) {
                    if (!documentation.empty()) {
                        documentation += "\n\n";
                    }
                    documentation += entry;
                }
            }
        }
        if (detail.empty() && selectedCallDetail.empty()) {
            return {};
        }

        std::string markdown;
        if (!selectedCallDetail.empty() && symbol && symbol->isServingSlot) {
            // A slot called on its server: the call is what its sender sees, and
            // the handler's own signature is no other overload of it.
            markdown = "```kex\n" + selectedCallDetail + "\n```";
        } else if (!selectedCallDetail.empty()) {
            markdown = "**Selected overload**\n\n```kex\n" + selectedCallDetail + "\n```";
            if (!detail.empty()) {
                markdown += "\n\n**Other overloads**\n\n```kex\n" + detail + "\n```";
            }
        } else {
            markdown = "```kex\n" + detail + "\n```";
        }
        // `push!` is not a function: the `!` is a marker that rebinds the
        // receiver, and what it calls is `push`. Signatures above are rendered
        // under that real name, so say where the bang went.
        if (lookupName != word.text) {
            markdown +=
                "\n\n`" + word.text + "` calls `" + lookupName + "` and rebinds the receiver.";
        }
        if (!documentation.empty()) {
            markdown +=
                "\n\n" +
                renderRdoc(documentation, documentationDecided ? selectedCallHover : nullptr);
        }
        SourceLocation start{
            document.path, static_cast<int>(params.position.line + 1),
            static_cast<int>(word.byteColumn)};
        SourceLocation end{
            document.path, static_cast<int>(params.position.line + 1),
            static_cast<int>(word.byteColumn + word.byteLength)};
        // Both carry their byte offset in the SYNTHETIC source (the same
        // one `hoverWordOffset` was computed from above) so a `.ket`
        // document's range can be translated back through its hole map,
        // same as a diagnostic's (kexhq/kex#317). Identity for `.kex`.
        start.startOffset = static_cast<int>(hoverWordOffset);
        end.startOffset = static_cast<int>(hoverWordOffset + word.byteLength);
        const auto translatedStart = translateKetLocation(document, start);
        const auto translatedEnd = translateKetLocation(document, end);
        if (!document.ketOriginalText.empty() && (!translatedStart || !translatedEnd)) {
            return {};
        }
        const std::string* rangeSource =
            document.ketOriginalText.empty() ? &document.text : &document.ketOriginalText;
        return ::lsp::Hover{
            .contents =
                ::lsp::MarkupContent{
                    .kind = ::lsp::MarkupKind::Markdown,
                    .value = std::move(markdown),
                },
            .range =
                ::lsp::Range{
                    .start = protocolPosition(*translatedStart, rangeSource),
                    .end = protocolPosition(*translatedEnd, rangeSource),
                },
        };
    }

    auto signatureHelp(::lsp::SignatureHelpParams&& params)
        -> ::lsp::requests::TextDocument_SignatureHelp::Result {
        verifyInitialized();
        const auto found = m_documents.find(params.textDocument.uri.toString());
        if (found == m_documents.end()) {
            return {};
        }
        const auto& document = found->second;
        size_t lineStart = 0;
        for (unsigned int line = 0; line < params.position.line; ++line) {
            const auto newline = document.text.find('\n', lineStart);
            if (newline == std::string::npos) {
                return {};
            }
            lineStart = newline + 1;
        }
        const auto lineEndPosition = document.text.find('\n', lineStart);
        const auto lineEnd =
            lineEndPosition == std::string::npos ? document.text.size() : lineEndPosition;
        const auto cursor =
            byteOffsetForUtf16Column(document.text, lineStart, lineEnd, params.position.character);
        size_t depth = 0;
        size_t open = std::string::npos;
        for (size_t i = cursor; i > 0; --i) {
            if (document.text[i - 1] == ')') {
                ++depth;
            } else if (document.text[i - 1] == '(') {
                if (depth) {
                    --depth;
                } else {
                    open = i - 1;
                    break;
                }
            }
        }
        if (open == std::string::npos) {
            return {};
        }
        size_t functionEnd = open;
        while (functionEnd &&
               std::isspace(static_cast<unsigned char>(document.text[functionEnd - 1]))) {
            --functionEnd;
        }
        size_t functionStart = functionEnd;
        while (functionStart &&
               (std::isalnum(static_cast<unsigned char>(document.text[functionStart - 1])) ||
                document.text[functionStart - 1] == '_' ||
                document.text[functionStart - 1] == '?')) {
            --functionStart;
        }
        const auto function = document.text.substr(functionStart, functionEnd - functionStart);
        const bool hasReceiver = functionStart > 0 && document.text[functionStart - 1] == '.';
        std::string receiver;
        std::string qualifier;
        if (hasReceiver) {
            const size_t receiverEnd = functionStart - 1;
            size_t receiverStart = receiverEnd;
            while (receiverStart &&
                   (std::isalnum(static_cast<unsigned char>(document.text[receiverStart - 1])) ||
                    document.text[receiverStart - 1] == '_' ||
                    document.text[receiverStart - 1] == '.')) {
                --receiverStart;
            }
            receiver = document.text.substr(receiverStart, receiverEnd - receiverStart);
            if (auto known = document.localReceiverTypes.find(receiver);
                known != document.localReceiverTypes.end()) {
                qualifier = known->second;
            } else {
                qualifier = receiver;
            }
        }

        ::lsp::Array<::lsp::SignatureInformation> signatures;
        auto append = [&](const std::vector<std::string>& names,
                          const std::vector<semantic::TypePtr>& types,
                          const semantic::TypePtr& result, bool addWithin = false) {
            auto displayedNames = names;
            // Type-only `:>` declarations carry no parameter names in their
            // interface metadata even though the matching implementation does
            // (`at :> Integer` / `let at(i)`). Completion already recovers
            // those names from the stdlib source index; signature help must do
            // the same or it renders a misleading `at()` signature.
            if (displayedNames.empty()) {
                if (auto known = m_standardParameterNames.find(function);
                    known != m_standardParameterNames.end()) {
                    const auto visibleCount =
                        types.size() - (hasReceiver && !types.empty() ? 1 : 0);
                    for (const auto& candidate : known->second) {
                        if (candidate.size() == visibleCount) {
                            displayedNames = candidate;
                            break;
                        }
                    }
                }
            }
            ::lsp::Array<::lsp::ParameterInformation> parameters;
            std::string label = function + "(";
            const size_t offset =
                types.size() > displayedNames.size() ? types.size() - displayedNames.size() : 0;
            for (size_t i = 0; i < displayedNames.size(); ++i) {
                if (i) {
                    label += ", ";
                }
                const auto parameter =
                    displayedNames[i] + ": " +
                    (i + offset < types.size() ? semantic::typeToString(types[i + offset]) : "Any");
                label += parameter;
                parameters.push_back({.label = parameter});
            }
            if (addWithin) {
                if (!displayedNames.empty()) {
                    label += ", ";
                }
                label += "within: Integer?";
                parameters.push_back({.label = ::lsp::String{"within: Integer?"}});
            }
            label += ')';
            if (result) {
                label += " -> " + semantic::typeToString(result);
            }
            signatures.push_back({
                .label = std::move(label),
                .parameters = std::move(parameters),
            });
        };

        const semantic::SymbolInfo* local = nullptr;
        if (hasReceiver && !qualifier.empty()) {
            if (qualifier.rfind("Server<", 0) == 0 && qualifier.ends_with('>')) {
                local = m_db.receiverSymbol(qualifier.substr(7, qualifier.size() - 8), function);
            }
            if (!local) {
                local = m_db.receiverSymbol(qualifier, function);
            }
        } else {
            local = m_db.findSymbol(function, document.path);
        }
        if (local && (!local->params.empty() || local->isServingSlot)) {
            std::vector<std::string> names;
            std::vector<semantic::TypePtr> types;
            for (const auto& [name, type] : local->params) {
                names.push_back(name);
                types.push_back(type);
            }
            semantic::TypePtr result;
            if (local->type) {
                if (const auto* callable = std::get_if<semantic::FuncType>(&local->type->kind)) {
                    result = callable->result;
                }
            }
            append(names, types, result, local->isServingSlot);
        }

        if (signatures.empty() && hasReceiver) {
            if (auto module = m_interfaces.modules.find(qualifier);
                module != m_interfaces.modules.end()) {
                if (auto overloads = module->second.exports.find(function);
                    overloads != module->second.exports.end()) {
                    for (const auto& overload : overloads->second) {
                        append(
                            overload.paramNames, overload.signature.params,
                            overload.signature.result);
                    }
                }
            }
            if (auto overloads = m_interfaces.receiverFunctions.find(function);
                overloads != m_interfaces.receiverFunctions.end()) {
                for (const auto& overload : overloads->second) {
                    if (overload.signature.params.empty()) {
                        continue;
                    }
                    const auto declared = semantic::typeToString(overload.signature.params.front());
                    const auto generic = declared.find('<');
                    const auto expected =
                        generic == std::string::npos ? declared : declared.substr(0, generic);
                    const auto actualGeneric = qualifier.find('<');
                    const auto actual = actualGeneric == std::string::npos
                                            ? qualifier
                                            : qualifier.substr(0, actualGeneric);
                    if (declared != qualifier && expected != actual) {
                        continue;
                    }
                    append(
                        overload.paramNames, overload.signature.params, overload.signature.result);
                }
            }
        } else if (signatures.empty()) {
            for (const auto& [_, module] : m_interfaces.modules) {
                if (!module.automaticImport) {
                    continue;
                }
                if (auto overloads = module.exports.find(function);
                    overloads != module.exports.end()) {
                    for (const auto& overload : overloads->second) {
                        append(
                            overload.paramNames, overload.signature.params,
                            overload.signature.result);
                    }
                }
            }
        }
        if (signatures.empty()) {
            return {};
        }
        const auto supplied = document.text.substr(open + 1, cursor - open - 1);
        const auto active = std::min<size_t>(
            std::count(supplied.begin(), supplied.end(), ','),
            signatures.front().parameters && !signatures.front().parameters->empty()
                ? signatures.front().parameters->size() - 1
                : 0);
        return ::lsp::SignatureHelp{
            .signatures = std::move(signatures),
            .activeSignature = 0,
            .activeParameter = static_cast<unsigned int>(active),
        };
    }

    auto definition(::lsp::DefinitionParams&& params)
        -> ::lsp::requests::TextDocument_Definition::Result {
        verifyInitialized();
        const auto key = params.textDocument.uri.toString();
        const auto found = m_documents.find(key);
        if (found == m_documents.end()) {
            return {};
        }
        const auto& document = found->second;
        // Same translation hover/completion do: the incoming position is in
        // the `.ket` template's own coordinates (kexhq/kex#317).
        if (!document.ketOriginalText.empty()) {
            auto synthetic = translateKetPositionToSynthetic(document, params.position);
            if (!synthetic) {
                return {};
            }
            params.position = *synthetic;
        }
        if (auto location = definitionIn(document, m_db, params.position)) {
            return ::lsp::Definition{std::move(*location)};
        }
        // What a `compiled do` block says is gone once it has run, and so is
        // the name of a constant one made, wherever it is used.
        auto& written = writtenView(document);
        if (auto location = definitionIn(written.document, written.db, params.position)) {
            return ::lsp::Definition{std::move(*location)};
        }
        return {};
    }

    // A document and the modules it uses with their `compiled do` blocks read
    // as ordinary code, checked when a name in one is first asked about.
    struct WrittenView {
        Workspace db;
        ProjectModules modules;
        Document document;
    };

    auto writtenView(const Document& document) -> WrittenView& {
        const auto [found, added] = m_writtenViews.try_emplace(document.path);
        auto& view = found->second;
        if (!added) {
            return view;
        }
        const module::Resolver::Remembering resolutions;
        view.document.path = document.path;
        view.document.text = document.text;
        view.document.companions = document.companions;
        view.db.setImportedInterfaces(&m_interfaces);
        view.db.setModuleRoots(documentModuleRoots(document.path));
        view.db.setReadsAsWritten(true);
        view.db.updateFile(document.path, document.text, document.companions);
        auto* state = view.db.fileState(document.path);
        if (!state) {
            return view;
        }
        mergeProjectModules(
            state->ast, document.path, projectModuleRoots(document.path), &m_interfaces,
            view.modules, /*asWritten=*/true);
        semantic::Analyzer analyzer(&m_interfaces);
        std::vector<std::string> entryFiles{document.path};
        entryFiles.insert(entryFiles.end(), document.companions.begin(), document.companions.end());
        analyzer.setEntryFiles(std::move(entryFiles));
        analyzer.setMissingModuleIsError(false);
        analyzer.setIndexesNames(true);
        const bool analyzed = analyzer.analyze(state->ast);
        view.db.setResolved(
            document.path, analyzer.nameIndex().symbols, analyzer.nameIndex().completionScopes);
        for (const auto& module : analyzer.referencedModules()) {
            view.db.ensureModule(module);
        }
        enrichRecordSymbols(*state, analyzer);
        recordNavigation(view.document, analyzer, state->ast, analyzed);
        return view;
    }

    // The module a name is: on a `using` line the one it brings in, and in
    // code the one the checker resolved the name to.
    auto moduleDefinition(
        const Document& document,
        Workspace& db,
        const ::lsp::Position& position,
        const WordAtPosition& word) -> std::optional<::lsp::Location> {
        std::string named;
        const auto reference = document.moduleReferences.find(
            Document::receiverKey(position.line + 1, word.byteColumn));
        if (reference != document.moduleReferences.end()) {
            named = reference->second;
        } else if (const auto* state = db.fileState(document.path)) {
            semantic::forEachUsing(state->ast, [&](const semantic::WrittenUsing& written) {
                if (written.location.file != document.path ||
                    written.location.line != static_cast<int>(position.line + 1)) {
                    return;
                }
                const auto& names = written.module.parts;
                if (std::ranges::find(names, word.text) != names.end() ||
                    written.alias == word.text) {
                    named = db.ensureModule(written.module.dotted(), written.within).value_or("");
                }
            });
            // The header of a module is where it is declared.
            ast::forEachDeclared<ast::ModuleDef>(state->ast, [&](const ast::ModuleDef& module) {
                if (module.location.file == document.path &&
                    module.location.line == static_cast<int>(position.line + 1)) {
                    named = module.name;
                }
            });
        }
        if (named.empty()) {
            return std::nullopt;
        }
        const auto* symbol = db.moduleSymbol(db.ensureModule(named).value_or(named));
        if (!symbol || symbol->definition.file.empty()) {
            return std::nullopt;
        }
        const auto* state = db.fileState(std::string(symbol->definition.file));
        return definitionLocation(
            document, symbol->definition, symbol->name.size(), state ? &state->source : nullptr);
    }

    auto definitionIn(const Document& document, Workspace& db, const ::lsp::Position& position)
        -> std::optional<::lsp::Location> {
        const auto word = wordAt(document.text, position.line, position.character);
        if (word.text.empty()) {
            return std::nullopt;
        }
        if (auto module = moduleDefinition(document, db, position, word)) {
            return module;
        }
        const auto qualifier =
            moduleQualifierBeforeWord(document.text, position.line, word.byteColumn);
        // A local, as the checker bound it: a use leads to its binding, and a
        // binding is its own definition. By name a `let offset` led to some
        // stdlib record's `offset` field.
        if (qualifier.empty()) {
            const auto at = Document::receiverKey(position.line + 1, word.byteColumn);
            std::optional<std::pair<int, int>> bound;
            if (const auto use = document.localDefinitions.find(at);
                use != document.localDefinitions.end()) {
                bound = use->second;
            } else if (document.bindingSites.contains(at)) {
                bound = std::pair{
                    static_cast<int>(position.line + 1), static_cast<int>(word.byteColumn)};
            }
            if (bound) {
                SourceLocation binding{document.path, bound->first, bound->second};
                if (auto location =
                        definitionLocation(document, binding, word.text.size(), &document.text)) {
                    return location;
                }
                return std::nullopt;
            }
            // A field read: the field's line in the record the checker read
            // it of.
            if (const auto read = document.fieldReads.find(at); read != document.fieldReads.end()) {
                const auto dot = read->second.rfind('.');
                const auto* record =
                    dot == std::string::npos
                        ? db.findSymbol(read->second, document.path)
                        : db.symbolInModule(
                              read->second.substr(0, dot), read->second.substr(dot + 1));
                if (record && record->kind == semantic::SymbolKind::Record &&
                    !record->definition.file.empty()) {
                    const auto* state = db.fileState(std::string(record->definition.file));
                    if (state) {
                        if (auto field =
                                fieldDeclaration(state->source, record->definition, word.text)) {
                            if (auto location = definitionLocation(
                                    document, *field, word.text.size(), &state->source)) {
                                return location;
                            }
                        }
                    }
                }
            }
        }
        const semantic::SymbolInfo* symbol =
            db.symbolAt(document.path, position.line + 1, word.byteColumn);
        // The checker's answer for this name, when the index has one; the
        // lookups below by name only stand in where it has none.
        // A call the checker decided is a type's own `make` function: that type's.
        // By name, the text search took the nearest `let render` above the call,
        // which is some other type's whenever theirs is declared later.
        if (!symbol && qualifier.empty()) {
            if (const auto own = document.ownDotCalls.find(
                    Document::receiverKey(position.line + 1, word.byteColumn));
                own != document.ownDotCalls.end()) {
                symbol = db.receiverSymbol(own->second, word.text);
                if (const auto dot = own->second.rfind('.'); !symbol && dot != std::string::npos) {
                    symbol = db.receiverSymbol(own->second.substr(dot + 1), word.text);
                }
            }
        }
        if (!symbol && !qualifier.empty()) {
            symbol = db.symbolInModule(qualifier, word.text);
            // Source collection currently stores a nested module under its
            // local name (`File`) while imported interfaces expose its fully
            // qualified identity (`FS.File`). Keep navigation useful until
            // those indexes share one canonical module key.
            if (!symbol) {
                if (const auto dot = qualifier.rfind('.'); dot != std::string::npos) {
                    symbol = db.symbolInModule(qualifier.substr(dot + 1), word.text);
                }
            }
        }
        size_t lineStart = 0;
        for (unsigned int current = 0; current < position.line; ++current) {
            const auto newline = document.text.find('\n', lineStart);
            if (newline == std::string::npos) {
                break;
            }
            lineStart = newline + 1;
        }
        // `t.text(…)` is a function of the receiver's type, found through
        // that type the way hover and signature help find it. By name alone
        // it was whichever `text` came first — a top-level one, or none from
        // a dependency — and a block parameter's receiver, typed only by the
        // block it is in, never resolved at all (kexhq/kex#541).
        if (!symbol && qualifier.empty()) {
            const auto wordEnd = lineStart + word.byteColumn - 1 + word.byteLength;
            const auto receiver = scanDotReceiver(document.text, wordEnd);
            if (receiver.valid) {
                auto type = receiverQualifier(
                    document, receiver, wordEnd, &m_interfaces, documentModuleRoots(document.path));
                if (const auto angle = type.find('<'); angle != std::string::npos) {
                    type.resize(angle);
                }
                if (!type.empty()) {
                    symbol = db.receiverSymbol(type, word.text);
                    if (const auto dot = type.rfind('.'); !symbol && dot != std::string::npos) {
                        symbol = db.receiverSymbol(type.substr(dot + 1), word.text);
                    }
                }
            }
        }
        // A buffer the checker could not check, or that does not parse (an
        // unfinished `lines.`), has no answer for a name it binds anew: found
        // in the text until it parses and checks again.
        const auto* parsed = db.fileState(document.path);
        const bool unfinished = !document.checked || (parsed && !parsed->sourceDiagnostics.empty());
        if (!symbol && qualifier.empty() && unfinished) {
            const auto referenceOffset = lineStart + word.byteColumn - 1;
            if (auto local = sourceLocalDefinition(
                    document.text, document.path, word.text,
                    referenceOffset ? referenceOffset - 1 : 0)) {
                if (auto location =
                        definitionLocation(document, *local, word.text.size(), &document.text)) {
                    return location;
                }
                return std::nullopt;
            }
        }
        if (!symbol || symbol->definition.file.empty()) {
            return std::nullopt;
        }
        const auto* state = db.fileState(std::string(symbol->definition.file));
        const std::string* source = state ? &state->source : nullptr;
        // A record answers for its fields: the field's own line, in that
        // record's declaration.
        if (symbol->kind == semantic::SymbolKind::Record && symbol->name != word.text && source &&
            std::any_of(symbol->fields.begin(), symbol->fields.end(), [&](const auto& field) {
                return field.first == word.text;
            })) {
            if (auto field = fieldDeclaration(*source, symbol->definition, word.text)) {
                if (auto location =
                        definitionLocation(document, *field, word.text.size(), source)) {
                    return location;
                }
            }
        }
        const auto declared =
            source ? atDeclaredName(*source, symbol->definition, symbol->name) : symbol->definition;
        if (auto location = definitionLocation(document, declared, symbol->name.size(), source)) {
            return location;
        }
        return std::nullopt;
    }

    // What a name at `position` refers to, and every place that refers to the
    // same: the declaration (when asked for) and the uses. How it was found
    // says what rename may do with it.
    struct ReferenceAnswer {
        enum class Kind {
            None,     // nothing the checker bound the name to
            Local,    // a local, as the checker bound it
            Declared, // a declaration the name index holds
            Imported, // a receiver function of an imported module
        };
        Kind kind = Kind::None;
        std::string word;
        const semantic::SymbolInfo* symbol = nullptr;
        std::vector<SourceLocation> locations;
    };

    auto referenceAnswer(
        const Document& document, const ::lsp::Position& position, bool includeDeclaration)
        -> ReferenceAnswer {
        ReferenceAnswer answer;
        const auto word = wordAt(document.text, position.line, position.character);
        if (word.text.empty()) {
            return answer;
        }
        answer.word = word.text;

        const auto qualifier =
            moduleQualifierBeforeWord(document.text, position.line, word.byteColumn);
        const semantic::SymbolInfo* symbol =
            m_db.symbolAt(document.path, position.line + 1, word.byteColumn);
        // The checker's answer for this name, when the index has one; the
        // lookups below by name only stand in where it has none.
        if (!symbol && !qualifier.empty()) {
            symbol = m_db.symbolInModule(qualifier, word.text);
            if (!symbol) {
                if (const auto dot = qualifier.rfind('.'); dot != std::string::npos) {
                    symbol = m_db.symbolInModule(qualifier.substr(dot + 1), word.text);
                }
            }
        }

        ensureReferenceIndex(word.text);
        if (m_referenceIndexReady) {
            const semantic::SymbolInfo* indexed = nullptr;
            if (symbol) {
                if (!symbol->module.empty()) {
                    indexed = m_referenceDb.symbolInModule(symbol->module, symbol->name);
                } else if (!symbol->makeTarget.empty()) {
                    indexed = m_referenceDb.receiverSymbol(symbol->makeTarget, symbol->name);
                } else {
                    indexed = m_referenceDb.findSymbol(
                        symbol->name, std::string(symbol->definition.file));
                }
            } else if (!qualifier.empty()) {
                indexed = m_referenceDb.symbolInModule(qualifier, word.text);
                if (!indexed) {
                    if (const auto dot = qualifier.rfind('.'); dot != std::string::npos) {
                        indexed =
                            m_referenceDb.symbolInModule(qualifier.substr(dot + 1), word.text);
                    }
                }
            }
            if (indexed) {
                symbol = indexed;
            }
        }

        std::unordered_set<std::string> seen;
        auto append = [&](const SourceLocation& location) {
            const auto identity = std::string(location.file) + ":" + std::to_string(location.line) +
                                  ":" + std::to_string(location.column);
            if (seen.insert(identity).second) {
                answer.locations.push_back(location);
            }
        };
        auto spellsWord = [&](const SourceLocation& location) {
            const auto* state = m_db.fileState(std::string(location.file));
            if (!state) {
                state = m_referenceDb.fileState(std::string(location.file));
            }
            if (!state || location.line < 1 || location.column < 1) {
                return false;
            }
            size_t offset = 0;
            for (int line = 1; line < location.line; ++line) {
                const auto newline = state->source.find('\n', offset);
                if (newline == std::string::npos) {
                    return false;
                }
                offset = newline + 1;
            }
            offset += static_cast<size_t>(location.column - 1);
            return offset + word.text.size() <= state->source.size() &&
                   state->source.compare(offset, word.text.size(), word.text) == 0;
        };
        // A local, as the checker bound it: its binding and every use the
        // checker bound to that binding. By name, every token spelling the
        // word was matched against a text search for the definition nearest
        // before it, which a shadowing `let`, a block parameter or a field of
        // the same name led astray.
        if (qualifier.empty()) {
            const auto at = Document::receiverKey(position.line + 1, word.byteColumn);
            std::optional<std::pair<int, int>> bound;
            if (const auto use = document.localDefinitions.find(at);
                use != document.localDefinitions.end()) {
                bound = use->second;
            } else if (document.bindingSites.contains(at)) {
                bound = std::pair{
                    static_cast<int>(position.line + 1), static_cast<int>(word.byteColumn)};
            }
            if (bound) {
                if (includeDeclaration) {
                    append(SourceLocation{document.path, bound->first, bound->second});
                }
                std::vector<SourceLocation> uses;
                for (const auto& [key, binding] : document.localDefinitions) {
                    if (binding == *bound) {
                        uses.push_back(
                            SourceLocation{
                                document.path, static_cast<int>(key >> 32),
                                static_cast<int>(key & 0xFFFFFFFFu)});
                    }
                }
                std::sort(uses.begin(), uses.end(), [](const auto& a, const auto& b) {
                    return std::pair{a.line, a.column} < std::pair{b.line, b.column};
                });
                for (const auto& use : uses) {
                    append(use);
                }
                answer.kind = ReferenceAnswer::Kind::Local;
                return answer;
            }
        }
        if (symbol) {
            if (includeDeclaration) {
                append(symbol->nameLocation.line > 0 ? symbol->nameLocation : symbol->definition);
            }
            for (const auto& reference : symbol->references) {
                if (spellsWord(reference)) {
                    append(reference);
                }
            }

            if (!qualifier.empty()) {
                const auto ownerKey = qualifier + "." + word.text;
                for (const auto& reference : m_indexedCallReferences) {
                    if (reference.ownerKey == ownerKey) {
                        append(reference.location);
                    }
                }
            }
            answer.kind = ReferenceAnswer::Kind::Declared;
            answer.symbol = symbol;
            return answer;
        }

        // Imported receiver functions have no source SymbolInfo in the current
        // compilation unit. The analyzer still records the exact selected
        // owner for every call; use it to keep overload families such as
        // Optional.or and Bits.or separate.
        const Document::HoverEntry* selectedCall = nullptr;
        for (const auto& entry : document.selectedCallEntries) {
            if (entry.line == position.line + 1 && word.byteColumn >= entry.byteColumn &&
                word.byteColumn < entry.byteColumn + entry.byteLength) {
                selectedCall = &entry;
                break;
            }
        }
        if (selectedCall && !selectedCall->documentationKey.empty()) {
            const auto separator = selectedCall->documentationKey.rfind('.');
            if (includeDeclaration && separator != std::string::npos) {
                if (const auto* declaration = m_db.receiverSymbol(
                        selectedCall->documentationKey.substr(0, separator), word.text)) {
                    append(declaration->definition);
                }
            }
            for (const auto& [_, open] : m_documents) {
                for (const auto& entry : open.selectedCallEntries) {
                    if (entry.documentationKey == selectedCall->documentationKey) {
                        append(
                            SourceLocation{
                                open.path, static_cast<int>(entry.line),
                                static_cast<int>(entry.byteColumn)});
                    }
                }
            }
            for (const auto& reference : m_indexedCallReferences) {
                if (reference.ownerKey == selectedCall->documentationKey) {
                    append(reference.location);
                }
            }
            answer.kind = ReferenceAnswer::Kind::Imported;
            return answer;
        }

        // A name no declaration answers: nothing the checker bound it to.
        return answer;
    }

    // What each function in view needs, at the end of its head: the inferred
    // capability requirements no source line writes (§9 fix 3).
    auto inlayHints(::lsp::InlayHintParams&& params)
        -> ::lsp::requests::TextDocument_InlayHint::Result {
        verifyInitialized();
        const auto found = m_documents.find(params.textDocument.uri.toString());
        // A `.ket` template's lines are not the analyzed text's.
        if (found == m_documents.end() || !found->second.ketOriginalText.empty()) {
            return nullptr;
        }
        const auto& document = found->second;
        ::lsp::Array<::lsp::InlayHint> hints;
        for (const auto& hint : document.capabilityHints) {
            if (hint.line < params.range.start.line || hint.line > params.range.end.line) {
                continue;
            }
            size_t start = 0;
            for (unsigned int line = 0; line < hint.line && start != std::string::npos; ++line) {
                start = document.text.find('\n', start);
                start = start == std::string::npos ? start : start + 1;
            }
            if (start == std::string::npos) {
                continue;
            }
            auto end = document.text.find('\n', start);
            end = end == std::string::npos ? document.text.size() : end;
            const auto column = utf16Column(
                document.text, static_cast<int>(hint.line + 1), static_cast<int>(end - start + 1));
            hints.push_back(
                ::lsp::InlayHint{
                    .position = {.line = hint.line, .character = static_cast<unsigned int>(column)},
                    .label = hint.label,
                    .paddingLeft = true,
                });
        }
        return hints;
    }

    auto references(::lsp::ReferenceParams&& params)
        -> ::lsp::requests::TextDocument_References::Result {
        verifyInitialized();
        const auto found = m_documents.find(params.textDocument.uri.toString());
        if (found == m_documents.end()) {
            return ::lsp::Array<::lsp::Location>{};
        }
        const auto answer =
            referenceAnswer(found->second, params.position, params.context.includeDeclaration);
        ::lsp::Array<::lsp::Location> result;
        for (const auto& location : answer.locations) {
            result.push_back(protocolLocation(location, answer.word));
        }
        return result;
    }

    // `name` where `location` starts, as a protocol location.
    auto protocolLocation(const SourceLocation& location, std::string_view name)
        -> ::lsp::Location {
        const auto* state = m_db.fileState(std::string(location.file));
        if (!state) {
            state = m_referenceDb.fileState(std::string(location.file));
        }
        const std::string* source = state ? &state->source : nullptr;
        auto end = location;
        end.column += static_cast<int>(name.size());
        return {
            .uri = ::lsp::Uri::fileUriFromPath(location.file),
            .range =
                {
                    .start = protocolPosition(location, source),
                    .end = protocolPosition(end, source),
                },
        };
    }

    // Why the name at `position` cannot be renamed, or nothing when it can.
    // Renamed is only what the checker bound: a local, or a declaration in
    // this workspace with the uses the name index found for it. Nothing is
    // renamed by its spelling.
    auto renameRefusal(const Document& document, const ReferenceAnswer& answer) const
        -> std::optional<std::string> {
        if (answer.word.empty()) {
            return "There is no name here to rename.";
        }
        if (!document.ketSegments.empty()) {
            return "Renaming is not supported in `.ket` templates yet.";
        }
        const auto& word = answer.word;
        if (kex::startsUppercase(word)) {
            return "Renaming types, modules and constants is not supported yet: `" + word +
                   "`'s uses in annotations are not all known to the checker's index.";
        }
        switch (answer.kind) {
            case ReferenceAnswer::Kind::None:
                return "`" + word + "` is nothing the checker resolved here.";
            case ReferenceAnswer::Kind::Imported:
                return "`" + word + "` is declared outside this workspace.";
            case ReferenceAnswer::Kind::Local: break;
            case ReferenceAnswer::Kind::Declared:
                if (!answer.symbol || answer.symbol->kind != semantic::SymbolKind::Function) {
                    return "Only functions and locals can be renamed yet.";
                }
                if (!answer.symbol->makeTarget.empty()) {
                    return "Renaming a `make` function is not supported yet: a call through "
                           "another receiver type may pick it at run time.";
                }
                // Its uses in other files are found through the workspace index.
                if (m_workspaceRoots.empty()) {
                    return "Open a workspace folder to rename `" + word +
                           "`: its uses in other files are found through it.";
                }
                if (m_referenceIndexPartial) {
                    return "Too many files spell `" + word +
                           "` for the workspace index to read them all, so a rename could miss "
                           "uses; open the files that use it.";
                }
                break;
        }
        if (answer.locations.empty()) {
            return "`" + word + "` has no declaration to rename.";
        }
        for (const auto& location : answer.locations) {
            if (!inWorkspace(std::string(location.file))) {
                return "`" + word + "` is declared or used outside this workspace (" +
                       std::string(location.file) + ").";
            }
        }
        return std::nullopt;
    }

    // Whether `path` is a file of this workspace (and not the standard
    // library's, wherever that is installed).
    auto inWorkspace(const std::string& path) const -> bool {
        const auto within = [](const std::string& file, const std::string& root) {
            std::error_code error;
            const auto relative =
                std::filesystem::weakly_canonical(file, error)
                    .lexically_relative(std::filesystem::weakly_canonical(root, error));
            return !relative.empty() && *relative.begin() != "..";
        };
        for (const auto& root : standardLibraryModuleRoots()) {
            if (within(path, root)) {
                return false;
            }
        }
        if (m_workspaceRoots.empty()) {
            return m_documents.contains(::lsp::Uri::fileUriFromPath(path).toString());
        }
        return std::any_of(
            m_workspaceRoots.begin(), m_workspaceRoots.end(),
            [&](const std::string& root) { return within(path, root); });
    }

    auto prepareRename(::lsp::PrepareRenameParams&& params)
        -> ::lsp::requests::TextDocument_PrepareRename::Result {
        verifyInitialized();
        const auto found = m_documents.find(params.textDocument.uri.toString());
        if (found == m_documents.end()) {
            return nullptr;
        }
        const auto& document = found->second;
        const auto answer = referenceAnswer(document, params.position, true);
        if (const auto refusal = renameRefusal(document, answer)) {
            throw ::lsp::RequestError(::lsp::MessageError::InvalidRequest, *refusal);
        }
        const auto word = wordAt(document.text, params.position.line, params.position.character);
        const auto name = renamedSpelling(answer.word);
        auto start = SourceLocation{
            document.path, static_cast<int>(params.position.line + 1),
            static_cast<int>(word.byteColumn)};
        return ::lsp::PrepareRenameResult{protocolLocation(start, name).range};
    }

    // The name a word spells: `push!` is `push` with the rebinding bang.
    static auto renamedSpelling(const std::string& word) -> std::string {
        return word.size() > 1 && word.back() == '!' ? word.substr(0, word.size() - 1) : word;
    }

    auto rename(::lsp::RenameParams&& params) -> ::lsp::requests::TextDocument_Rename::Result {
        verifyInitialized();
        const auto found = m_documents.find(params.textDocument.uri.toString());
        if (found == m_documents.end()) {
            return nullptr;
        }
        const auto& document = found->second;
        const auto answer = referenceAnswer(document, params.position, true);
        if (const auto refusal = renameRefusal(document, answer)) {
            throw ::lsp::RequestError(::lsp::MessageError::InvalidRequest, *refusal);
        }
        const auto refuse = [](const std::string& why) {
            throw ::lsp::RequestError(::lsp::MessageError::InvalidRequest, why);
        };
        const auto oldName = renamedSpelling(answer.word);
        const auto& newName = params.newName;
        if (newName == oldName) {
            return ::lsp::WorkspaceEdit{};
        }
        // The new name is one lowercase name as the lexer reads it, so not a
        // keyword, and no `!`, which is the call's, not the name's.
        {
            Lexer lexer(newName, "<rename>");
            const auto tokens = lexer.tokenizeAll();
            if (tokens.size() != 2 || tokens[0].type != TokenType::LowerIdent ||
                tokens[0].value != newName) {
                refuse("`" + newName + "` is not a name a function or local can have.");
            }
        }

        // The text of each file an edit lands in, and the edits by file.
        std::map<std::string, std::vector<SourceLocation>> byFile;
        for (const auto& location : answer.locations) {
            byFile[std::string(location.file)].push_back(location);
        }
        const auto textOf = [&](const std::string& path) -> std::optional<std::string> {
            if (const auto open = m_documents.find(::lsp::Uri::fileUriFromPath(path).toString());
                open != m_documents.end()) {
                return open->second.text;
            }
            if (const auto* state = m_db.fileState(path)) {
                return state->source;
            }
            if (const auto* state = m_referenceDb.fileState(path)) {
                return state->source;
            }
            return std::nullopt;
        };

        ::lsp::Map<::lsp::DocumentUri, ::lsp::Array<::lsp::TextEdit>> changes;
        for (auto& [path, locations] : byFile) {
            const auto text = textOf(path);
            if (!text) {
                refuse("Could not read " + path + ".");
            }
            // Each edit replaces the old name exactly where it is written.
            for (const auto& location : locations) {
                const auto offset = offsetOfLocation(*text, location);
                if (offset == std::string::npos ||
                    text->compare(offset, oldName.size(), oldName) != 0) {
                    refuse(
                        "`" + oldName + "` is not written where the checker recorded it, " + path +
                        ":" + std::to_string(location.line) + ":" +
                        std::to_string(location.column) + ".");
                }
            }
            // The checker's scope at each one: the new name already meaning
            // something there would be shadowed, or would capture the uses.
            Document probe;
            const Document* scoped = &document;
            if (path != document.path) {
                if (const auto open =
                        m_documents.find(::lsp::Uri::fileUriFromPath(path).toString());
                    open != m_documents.end()) {
                    scoped = &open->second;
                } else {
                    probe.path = path;
                    probe.text = *text;
                    scoped = &probe;
                }
            }
            if (const auto checked = checkAsDocument(*scoped, path, *text)) {
                for (const auto& location : locations) {
                    if (const auto* at = scopeAt(*checked, path, location.line, location.column)) {
                        const auto names = checked->analyzer->bareCompletions(*at);
                        if (std::find(names.begin(), names.end(), newName) != names.end()) {
                            refuse(
                                "`" + newName + "` already names something at " + path + ":" +
                                std::to_string(location.line) + ":" +
                                std::to_string(location.column) + ".");
                        }
                    }
                }
            }
            auto& edits = changes[::lsp::Uri::fileUriFromPath(path)];
            for (const auto& location : locations) {
                edits.push_back(
                    ::lsp::TextEdit{
                        .range = protocolLocation(location, oldName).range,
                        .newText = newName,
                    });
            }
        }

        // Renamed within one file, the file is checked as it would read: a
        // rename that changes what it means (a new error) is refused.
        if (byFile.size() == 1) {
            const auto& [path, locations] = *byFile.begin();
            auto text = *textOf(path);
            auto ordered = locations;
            std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
                return std::pair{a.line, a.column} > std::pair{b.line, b.column};
            });
            const auto errors = [&](const std::string& source) -> std::vector<std::string> {
                Document probe;
                probe.path = path;
                probe.text = source;
                if (path == document.path) {
                    probe.companions = document.companions;
                }
                std::vector<std::string> messages;
                if (const auto checked = checkAsDocument(probe, path, source)) {
                    for (const auto& diagnostic : checked->analyzer->diagnostics()) {
                        if (diagnostic.level == semantic::Diagnostic::Level::Error) {
                            messages.push_back(diagnostic.message);
                        }
                    }
                }
                return messages;
            };
            const auto before = errors(text);
            for (const auto& location : ordered) {
                text.replace(offsetOfLocation(text, location), oldName.size(), newName);
            }
            const auto after = errors(text);
            if (after.size() > before.size()) {
                for (const auto& message : after) {
                    if (std::find(before.begin(), before.end(), message) == before.end()) {
                        refuse(
                            "Renaming `" + oldName + "` to `" + newName +
                            "` would not check: " + message);
                    }
                }
            }
            // Back to the buffer as it is, for the answers that follow.
            (void)checkAsDocument(document, document.path, document.text);
        }
        return ::lsp::WorkspaceEdit{.changes = std::move(changes)};
    }

    void registerHandlers() {
        m_handler
            .add<::lsp::requests::Initialize>(
                [this](::lsp::InitializeParams&& params) { return initialize(std::move(params)); })
            .add<::lsp::notifications::Initialized>([](::lsp::InitializedParams&&) {})
            .add<::lsp::requests::Shutdown>([this]() {
                m_cleanShutdown = true;
                return ::lsp::requests::Shutdown::Result{};
            })
            .add<::lsp::notifications::Exit>([this]() { m_running = false; })
            .add<::lsp::notifications::TextDocument_DidOpen>(
                [this](::lsp::DidOpenTextDocumentParams&& params) {
                    auto& document = params.textDocument;
                    update(document.uri, std::move(document.text), document.version);
                })
            .add<::lsp::notifications::TextDocument_DidChange>(
                [this](::lsp::DidChangeTextDocumentParams&& params) {
                    if (params.contentChanges.empty()) {
                        return;
                    }
                    auto& change = params.contentChanges.back();
                    if (auto* whole =
                            std::get_if<::lsp::TextDocumentContentChangeWholeDocument>(&change)) {
                        update(
                            params.textDocument.uri, std::move(whole->text),
                            params.textDocument.version);
                    }
                })
            .add<::lsp::notifications::TextDocument_DidSave>(
                [this](::lsp::DidSaveTextDocumentParams&& params) {
                    verifyInitialized();
                    const auto found = m_documents.find(params.textDocument.uri.toString());
                    if (found != m_documents.end()) {
                        publishDiagnostics(params.textDocument.uri, found->second);
                    }
                })
            .add<::lsp::notifications::TextDocument_DidClose>(
                [this](::lsp::DidCloseTextDocumentParams&& params) {
                    verifyInitialized();
                    const auto key = params.textDocument.uri.toString();
                    if (auto found = m_documents.find(key); found != m_documents.end()) {
                        m_db.removeFile(found->second.path);
                        m_documents.erase(found);
                        m_referenceIndexReady = false;
                        m_referenceIndexWord.clear();
                    }
                    m_handler
                        .sendNotification<::lsp::notifications::TextDocument_PublishDiagnostics>({
                            .uri = params.textDocument.uri,
                            .diagnostics = {},
                        });
                })
            .add<::lsp::requests::TextDocument_Completion>(
                [this](::lsp::CompletionParams&& params) { return completions(std::move(params)); })
            .add<::lsp::requests::TextDocument_Hover>(
                [this](::lsp::HoverParams&& params) { return hover(std::move(params)); })
            .add<::lsp::requests::TextDocument_SignatureHelp>(
                [this](::lsp::SignatureHelpParams&& params) {
                    return signatureHelp(std::move(params));
                })
            .add<::lsp::requests::TextDocument_Definition>(
                [this](::lsp::DefinitionParams&& params) { return definition(std::move(params)); })
            .add<::lsp::requests::TextDocument_References>(
                [this](::lsp::ReferenceParams&& params) { return references(std::move(params)); })
            .add<::lsp::requests::TextDocument_InlayHint>(
                [this](::lsp::InlayHintParams&& params) { return inlayHints(std::move(params)); })
            .add<::lsp::requests::TextDocument_PrepareRename>(
                [this](::lsp::PrepareRenameParams&& params) {
                    return prepareRename(std::move(params));
                })
            .add<::lsp::requests::TextDocument_Rename>(
                [this](::lsp::RenameParams&& params) { return rename(std::move(params)); })
            .add<::lsp::requests::TextDocument_CodeAction>(
                [this](::lsp::CodeActionParams&& params) { return codeActions(std::move(params)); })
            .add<::lsp::requests::TextDocument_OnTypeFormatting>(
                [this](::lsp::DocumentOnTypeFormattingParams&& params) {
                    return onTypeFormatting(std::move(params));
                });
    }

    Iostream m_stream;
    ::lsp::Connection m_connection;
    ::lsp::MessageHandler m_handler;
    semantic::ImportedInterfaces m_interfaces;
    std::unordered_map<std::string, std::vector<std::string>> m_standardDocumentation;
    // documentationByDeclaration of each file outside the workspace a call
    // reached (the standard library's), read once.
    std::unordered_map<std::string, std::unordered_map<int, std::string>>
        m_declarationDocumentation;
    std::unordered_map<std::string, std::vector<std::vector<std::string>>> m_standardParameterNames;
    Workspace m_db;
    Workspace m_referenceDb;
    // Where a buffer mid-edit is checked for completion (checkAsDocument),
    // apart from the document's own last good check.
    Workspace m_recoveryDb;
    std::unordered_map<std::string, Document> m_documents;
    // The sibling modules merged into each document's AST. Keyed by document
    // because the merged items borrow their `location.file` from these
    // strings, so they must live exactly as long as that AST does.
    std::unordered_map<std::string, ProjectModules> m_projectModules;
    // Made on demand from what the documents say now (writtenView).
    std::unordered_map<std::string, WrittenView> m_writtenViews;
    std::vector<std::string> m_workspaceRoots;
    std::vector<std::string> m_configuredSourceRoots;
    std::vector<IndexedCallReference> m_indexedCallReferences;
    std::vector<std::string> m_referenceIndexedPaths;
    // What the indexed files' merged modules are read from, as long as the
    // index holds them.
    std::vector<std::shared_ptr<ProjectModules>> m_referenceProjectModules;
    // Whether the index left files out (too many spell the word): their uses
    // are not among its references.
    bool m_referenceIndexPartial = false;
    bool m_referenceIndexReady = false;
    std::string m_referenceIndexWord;
    bool m_running = true;
    bool m_initialized = false;
    bool m_snippetSupport = false;
    bool m_cleanShutdown = false;
};

} // namespace

auto run(std::istream& input, std::ostream& output, const std::string& runtimeBeamDir) -> int {
    try {
        return Server(input, output, runtimeBeamDir).run();
    } catch (const std::exception& error) {
        std::cerr << "kex --lsp: " << error.what() << '\n';
        return 1;
    }
}

} // namespace kex::lsp
