// What both REPLs share: classifying an input, the text helpers that find a
// definition's name or a binding's pattern, line input (readline, history,
// `--eval` scripts), Tab completion, and `/with` capability replacements.
#include "../hir/hir.hxx"
#include "../common/diagnostics.hxx"
#include "../common/name_case.hxx"
#include "../lexer/lexer.hxx"
#include "../module/discovery.hxx"
#include "../module/resolver.hxx"
#include "../parser/parser.hxx"
#include "../semantic/analyzer.hxx"
#include "../semantic/symbol_info.hxx"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <deque>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#ifndef __EMSCRIPTEN__
#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <unistd.h>
#include <unordered_set>
#endif
#include "../common/repl_commands.hxx"
#include "../semantic/completion_at.hxx"
#include "../semantic/symbol_queries.hxx"
#include <functional>
#include "../driver/build_support.hxx"
#include "input.hxx"
#include "session.hxx"

using kex::module::moduleHeaderOf;
using kex::module::skippedByModuleWalk;
using kex::module::standardModuleRoots;

std::function<ReplCompletionContext()> g_replCompletionContext;
ReplCompletionBase* g_replCompletionBase = nullptr;
// Earlier lines of a multi-line input still being typed (`make X do` …), so a
// line inside a block completes with the block around it.
std::string g_replPendingInput;

// Whether an input is a top-level declaration rather than code for `main`.
auto replInputIsDeclaration(const std::string& input) -> bool {
    size_t i = input.find_first_not_of(" \t\n");
    if (i == std::string::npos) {
        return false;
    }
    size_t end = i;
    while (end < input.size() && (kex::isNameByte(input[end]) || input[end] == '_')) {
        ++end;
    }
    const auto word = input.substr(i, end - i);
    for (const char* keyword :
         {"module", "capability", "type", "distinct", "record", "trait", "make", "serving",
          "compiled", "using"}) {
        if (word == keyword) {
            return true;
        }
    }
    if (word != "let" && word != "foul") {
        return false;
    }
    // `let f(x) = …` defines a function; `let x = …` binds a local.
    i = input.find_first_not_of(" \t", end);
    if (i == std::string::npos || !kex::startsLowercase(std::string_view(input).substr(i))) {
        return false;
    }
    while (i < input.size() &&
           (kex::isNameByte(input[i]) || input[i] == '_' || input[i] == '?' || input[i] == '!')) {
        ++i;
    }
    i = input.find_first_not_of(" \t", i);
    return i != std::string::npos && input[i] != '=';
}

// The modules under the REPL's source roots, by the name each file declares:
// what a dotted name typed at the prompt can lead to. Only each file's header
// is read, so `DB.` costs no parsing.
//
// The walk below a root can be large: with no `lib` or `src` the root is the
// working directory itself, and a REPL opened above several checkouts read
// every one of them on the first Tab, which held the prompt (keys included)
// for seconds. The walk skips the standard library
// at any depth and any nested checkout, and it runs on its own thread from
// the REPL's start, so Tab never waits for it: until it is done, Tab offers
// no modules from the roots. `/complete` waits, so a script gets them all.
namespace {

auto walkRootModules(
    const std::vector<std::string>& roots, const std::unordered_set<std::string>& standard)
    -> std::vector<std::string> {
    namespace fs = std::filesystem;
    std::set<std::string> found;
    auto isStandard = [&](const fs::path& path) {
        std::error_code ec;
        return standard.contains(fs::weakly_canonical(path, ec).string());
    };
    for (const auto& root : roots) {
        std::error_code ec;
        if (isStandard(root)) {
            continue;
        }
        fs::recursive_directory_iterator walk(
            root, fs::directory_options::skip_permission_denied, ec);
        for (; !ec && walk != fs::recursive_directory_iterator(); walk.increment(ec)) {
            const auto& entry = *walk;
            const auto name = entry.path().filename().string();
            if (entry.is_directory(ec)) {
                // Another checkout below the root is another project, and
                // the standard library is the prelude's.
                if (skippedByModuleWalk(name) || fs::exists(entry.path() / ".git", ec) ||
                    isStandard(entry.path())) {
                    walk.disable_recursion_pending();
                }
                continue;
            }
            if (entry.path().extension() != ".kex" || name.ends_with(".spec.kex")) {
                continue;
            }
            if (const auto header = moduleHeaderOf(entry.path()); header && !header->name.empty()) {
                found.insert(header->name);
            }
        }
    }
    return {found.begin(), found.end()};
}

struct RootModuleScan {
    std::mutex mutex;
    std::condition_variable finished;
    bool done = false;
    std::vector<std::string> modules;
};

auto rootModuleScan() -> std::shared_ptr<RootModuleScan>& {
    static std::shared_ptr<RootModuleScan> scan;
    return scan;
}

} // namespace

auto ReplCompletionBase::symbols() const -> std::vector<kex::semantic::SymbolInfo> {
    std::vector<kex::semantic::SymbolInfo> all;
    if (withPrelude) {
        all = preludeCompletionSymbols();
    }
    for (const auto& [_, symbols] : loaded) {
        all.insert(all.end(), symbols.begin(), symbols.end());
    }
    return all;
}

static auto startReplRootModuleScan() -> void {
    auto& scan = rootModuleScan();
    if (scan) {
        return;
    }
    scan = std::make_shared<RootModuleScan>();
    // The roots are fixed when the session starts, so they are read here, on
    // this thread, and the walk itself touches nothing shared.
    auto roots = moduleRootsFor((std::filesystem::current_path() / "<repl>").string());
    auto standard = standardModuleRoots();
    auto run = [scan, roots = std::move(roots), standard = std::move(standard)] {
        auto modules = walkRootModules(roots, standard);
        {
            std::lock_guard lock(scan->mutex);
            scan->modules = std::move(modules);
            scan->done = true;
        }
        scan->finished.notify_all();
    };
#ifdef __EMSCRIPTEN__
    run();
#else
    // Detached: a session that ends first does not wait for the walk.
    std::thread(std::move(run)).detach();
#endif
}

// The modules found, or none while the walk is still running and `wait` is
// false.
auto replRootModules(bool wait) -> const std::vector<std::string>& {
    static const std::vector<std::string> none;
    startReplRootModuleScan();
    const auto& scan = rootModuleScan();
    std::unique_lock lock(scan->mutex);
    if (wait) {
        scan->finished.wait(lock, [&] { return scan->done; });
    }
    // Written once, under the lock, before `done`; never changed after.
    return scan->done ? scan->modules : none;
}

// Completions for a dotted name the REPL's own index cannot know: a module
// under a source root. `qualified` is the path up to the word being typed
// (`DB.Repositories.Users.`, or "" for a bare word). The module it names is
// loaded into the index the first time, so its members complete as the
// prelude's do; and the next part of every module whose name it begins
// (`DB.` offers `Repositories`, `Schema`, `Store`) is offered too.
auto replRootCompletions(
    const std::string& qualified,
    const std::string& word,
    bool wait,
    const kex::semantic::ImportedInterfaces& interfaces) -> std::vector<std::string> {
    std::vector<std::string> matches;
    if (!g_replCompletionBase) {
        return matches;
    }
    if (!qualified.empty()) {
        const auto module = qualified.substr(0, qualified.size() - 1);
        const auto roots = moduleRootsFor((std::filesystem::current_path() / "<repl>").string());
        kex::module::Resolver resolver(roots);
        // Its declarations only, as a `using` loads it (kexhq/kex#323). One the
        // session has compiled is listed from its interface.
        if (const auto resolved = resolver.resolve(module);
            resolved && !interfaces.modules.contains(module) &&
            !g_replCompletionBase->loaded.contains(resolved->path)) {
            g_replCompletionBase->loaded[resolved->path] =
                kex::semantic::symbolsOfFiles({resolved->path}, roots);
        }
        auto base = g_replCompletionBase->symbols();
        for (auto& match :
             kex::semantic::completionsFor({{"<base>", &base}}, qualified + word, &interfaces)) {
            if (match.rfind(qualified, 0) == 0) {
                matches.push_back(match.substr(qualified.size()));
            }
        }
    }
    for (const auto& module : replRootModules(wait)) {
        if (module.rfind(qualified + word, 0) != 0) {
            continue;
        }
        const auto rest = module.substr(qualified.size());
        matches.push_back(rest.substr(0, rest.find('.')));
    }
    return matches;
}

// Completions for `line` at byte offset `point`. `replaceFrom` is where, in
// `line`, the word each match replaces starts.
auto replCompleteAt(const std::string& line, size_t point, bool waitForModules)
    -> kex::semantic::CompletionAt {
    if (!g_replCompletionBase) {
        return {};
    }
    const auto context =
        g_replCompletionContext ? g_replCompletionContext() : ReplCompletionContext{};
    const auto& interfaces = context.interfaces ? *context.interfaces : preludeSemanticInterfaces();
    const kex::semantic::CompletionChecker check =
        context.check ? context.check : checkForCompletion;
    const auto input = g_replPendingInput.empty() ? line : g_replPendingInput + "\n" + line;
    const bool declaration = replInputIsDeclaration(input);
    auto completion = kex::semantic::completeReplInput(
        g_replCompletionBase->symbols(), check, context.definitions, context.bindings, input, line,
        point, declaration, &interfaces);
    // A name that is not an expression's member — `DB.`, `DB.Repositories.Us`,
    // `Conf` — may be a module under a source root the index has not loaded.
    if (completion.qualifier.empty()) {
        const auto isWord = [](unsigned char c) {
            return kex::isNameByte(static_cast<char>(c)) || c == '?' || c == '!';
        };
        const auto end = std::min(point, line.size());
        size_t wordStart = end;
        while (wordStart > 0 && isWord(static_cast<unsigned char>(line[wordStart - 1]))) {
            --wordStart;
        }
        size_t pathStart = wordStart;
        while (pathStart > 0 && (isWord(static_cast<unsigned char>(line[pathStart - 1])) ||
                                 line[pathStart - 1] == '.')) {
            --pathStart;
        }
        const auto qualified = line.substr(pathStart, wordStart - pathStart);
        const auto word = line.substr(wordStart, end - wordStart);
        // Only a module path: a lower-case part before the word (`users.`) is a
        // value, which the analyzer has already answered for.
        const bool modulePath = qualified.empty() ? !word.empty() && kex::startsUppercase(word)
                                                  : kex::startsUppercase(qualified);
        if (modulePath) {
            for (auto& match : replRootCompletions(qualified, word, waitForModules, interfaces)) {
                completion.matches.push_back(std::move(match));
            }
            std::sort(completion.matches.begin(), completion.matches.end());
            completion.matches.erase(
                std::unique(completion.matches.begin(), completion.matches.end()),
                completion.matches.end());
        }
    }
    return completion;
}

// `/complete <prefix>`: each completed word, in full.
auto printReplCompletions(const std::string& prefix) -> void {
    const auto completion = replCompleteAt(prefix, prefix.size(), true);
    if (completion.matches.empty()) {
        std::cout << "  (no completions for \"" << prefix << "\")\n";
        return;
    }
    for (const auto& match : completion.matches) {
        std::cout << "  " << prefix.substr(0, completion.replaceFrom) << match << "\n";
    }
}

// Lexical incompleteness shared by both REPLs. Block (`do`/`end`) continuation
// is tracked separately because it is Kex grammar rather than delimiter state.
// This scanner deliberately ignores delimiters inside strings and comments.
auto replHasOpenDelimiter(const std::string& source) -> bool {
    enum class Mode { Normal, DoubleString, Char, RawString, InterpolatedRawString, Comment };
    Mode mode = Mode::Normal;
    int parens = 0;
    int brackets = 0;
    int braces = 0;
    int interpolationBraces = 0;

    for (size_t i = 0; i < source.size(); i++) {
        char c = source[i];
        switch (mode) {
            case Mode::Comment:
                if (c == '\n') {
                    mode = Mode::Normal;
                }
                break;
            case Mode::DoubleString:
                if (c == '\\' && i + 1 < source.size()) {
                    i++;
                } else if (c == '"') {
                    mode = Mode::Normal;
                }
                break;
            case Mode::Char:
                if (c == '\\' && i + 1 < source.size()) {
                    i++;
                } else if (c == '\'') {
                    mode = Mode::Normal;
                }
                break;
            case Mode::RawString:
                if (c == '`') {
                    if (i + 1 < source.size() && source[i + 1] == '`') {
                        i++;
                    } else {
                        mode = Mode::Normal;
                    }
                }
                break;
            case Mode::InterpolatedRawString:
                if (c == '$' && i + 2 < source.size() && source[i + 1] == '$' &&
                    source[i + 2] == '{') {
                    i += 2;
                } else if (c == '$' && i + 1 < source.size() && source[i + 1] == '{') {
                    interpolationBraces++;
                    i++;
                } else if (interpolationBraces > 0 && c == '{') {
                    interpolationBraces++;
                } else if (interpolationBraces > 0 && c == '}') {
                    interpolationBraces--;
                } else if (c == '`') {
                    if (i + 1 < source.size() && source[i + 1] == '`') {
                        i++;
                    } else {
                        mode = Mode::Normal;
                    }
                }
                break;
            case Mode::Normal:
                if (c == '#') {
                    mode = Mode::Comment;
                } else if (c == '"') {
                    mode = Mode::DoubleString;
                } else if (c == '\'') {
                    mode = Mode::Char;
                } else if (c == '`') {
                    mode = i > 0 && source[i - 1] == '$' ? Mode::InterpolatedRawString
                                                         : Mode::RawString;
                } else if (c == '(') {
                    parens++;
                } else if (c == ')' && parens > 0) {
                    parens--;
                } else if (c == '[') {
                    brackets++;
                } else if (c == ']' && brackets > 0) {
                    brackets--;
                } else if (c == '{') {
                    braces++;
                } else if (c == '}' && braces > 0) {
                    braces--;
                }
                break;
        }
    }

    return mode == Mode::DoubleString || mode == Mode::RawString ||
           mode == Mode::InterpolatedRawString || interpolationBraces > 0 || parens > 0 ||
           brackets > 0 || braces > 0;
}

// The parameter patterns of a clause, with variable names flattened to `_`:
// `let fact(0)` → "(0)", `let fact(n)` and `let fact(k)` → "(_)". Two clauses
// with the same head match the same inputs, so entering one replaces the
// other; different heads accumulate. Returns nothing when the line is not a
// parameterised clause (a plain `let x = ...`, a record, a module).
auto replClauseHead(const std::string& source) -> std::optional<std::string> {
    size_t offset = 0;
    if (source.rfind("foul ", 0) == 0) {
        offset = 5;
    } else if (source.rfind("let ", 0) == 0) {
        offset = 4;
    } else {
        return std::nullopt;
    }
    while (offset < source.size() && std::isspace((unsigned char)source[offset])) {
        offset++;
    }
    if (offset < source.size() && kex::startsUppercase(std::string_view(source).substr(offset))) {
        return std::nullopt;
    }
    size_t i = offset;
    while (i < source.size() && (kex::isNameByte(source[i]) || source[i] == '_')) {
        i++;
    }
    if (i == offset) {
        return std::nullopt;
    }
    if (i < source.size() && (source[i] == '?' || source[i] == '!')) {
        i++;
    }
    if (i >= source.size() || source[i] != '(') {
        return std::nullopt;
    }

    std::string head;
    int depth = 0;
    bool inWord = false;
    std::string word;
    const auto flush = [&]() {
        if (!inWord) {
            return;
        }
        // A bare lowercase identifier is a binding, so any name stands for the
        // same set of inputs; a literal or constructor is matched as written.
        const bool binding = kex::startsLowercase(word);
        head += binding ? "_" : word;
        word.clear();
        inWord = false;
    };
    for (; i < source.size(); i++) {
        const char c = source[i];
        if (kex::isNameByte(c) || c == '_') {
            word += c;
            inWord = true;
            continue;
        }
        flush();
        if (c == '(') {
            depth++;
        }
        if (std::isspace((unsigned char)c)) {
            continue;
        }
        // The type annotation on a parameter does not change what it matches.
        if (c == ':') {
            while (i + 1 < source.size() && source[i + 1] != ',' && source[i + 1] != ')') {
                i++;
            }
            continue;
        }
        head += c;
        if (c == ')') {
            if (--depth == 0) {
                return head;
            }
        }
    }
    return std::nullopt;
}

// Whether `type` — as the REPL displays it — is usable as the annotation of a
// replayed binding: it must parse and check as `let x : <type> = <untyped>`
// against the session's definitions. Displayed types are not always source
// (`Unknown`, free type variables), and a replay line that failed to check
// would break every later input, so anything doubtful is refused.
auto replTypeAnnotates(
    const std::string& definitions,
    const std::string& type,
    const std::function<void(kex::ast::Program&)>& prepare) -> bool {
    if (type.empty() || type.find("Unknown") != std::string::npos) {
        return false;
    }
    try {
        const auto source = definitions + "main do\n  let __replTyped : " + type +
                            " = BEAM.erlang.get(:kexreplprobe)\n" + "  __replTyped\nend\n";
        kex::Lexer lexer(source, "<repl>");
        kex::Parser parser(lexer.tokenizeAll(), "<repl>");
        auto program = parser.parseProgram();
        if (!parser.diagnostics().empty()) {
            return false;
        }
        if (prepare) {
            prepare(program);
        }
        kex::semantic::Analyzer analyzer(&preludeSemanticInterfaces());
        return analyzer.analyze(program);
    } catch (...) {
        return false;
    }
}

// `compiled do … end` declares what its body generates, so a REPL input that
// is one is a definition, not an expression to wrap in `main`.
auto isReplCompiledBlock(const std::string& source) -> bool {
    if (source.rfind("compiled", 0) != 0) {
        return false;
    }
    auto after = source.find_first_not_of(" \t", 8);
    return after != 8 && after != std::string::npos && source.compare(after, 2, "do") == 0 &&
           (after + 2 == source.size() || !kex::isNameByte(source[after + 2]));
}

auto replDefinitionName(const std::string& source) -> std::string {
    // A `compiled do` block names nothing itself, but the BEAM REPL keys its
    // session definitions by name, so each block gets a number of its own.
    if (isReplCompiledBlock(source)) {
        static int blocks = 0;
        return "compiled block " + std::to_string(++blocks);
    }
    size_t off = 0;
    if (source.rfind("foul module ", 0) == 0) {
        off = 12;
    } else if (source.rfind("foul ", 0) == 0) {
        off = 5;
    } else if (source.rfind("let ", 0) == 0) {
        off = 4;
    } else if (source.rfind("type ", 0) == 0) {
        off = 5;
    } else if (source.rfind("record ", 0) == 0) {
        off = 7;
    } else if (source.rfind("module ", 0) == 0) {
        off = 7;
    } else if (source.rfind("make ", 0) == 0) {
        off = 5;
    } else if (source.rfind("using ", 0) == 0) {
        off = 6;
    } else if (source.rfind("serving ", 0) == 0) {
        // Keyed apart from the record it serves: both would otherwise be
        // "Entries", and defining the protocol would drop the record itself.
        // A second `serving Entries` still replaces the first.
        off = 8;
        while (off < source.size() && std::isspace((unsigned char)source[off])) {
            off++;
        }
        size_t end = off;
        while (end < source.size() &&
               (kex::isNameByte(source[end]) || source[end] == '_' || source[end] == '.')) {
            end++;
        }
        return "serving " + source.substr(off, end - off);
    }
    while (off < source.size() && std::isspace((unsigned char)source[off])) {
        off++;
    }
    if (source.compare(off, 6, "final:") == 0) {
        off += 6;
        while (off < source.size() && std::isspace((unsigned char)source[off])) {
            off++;
        }
    }
    size_t end = off;
    while (end < source.size() &&
           (kex::isNameByte(source[end]) || source[end] == '_' || source[end] == '.' ||
            source[end] == '?' || source[end] == '!')) {
        end++;
    }
    return source.substr(off, end - off);
}

// `name :` opens a signature: no expression starts that way (Parser's
// top-level rule).
auto replStartsWithSignature(const std::string& source) -> bool {
    if (!kex::startsLowercase(source)) {
        return false;
    }
    try {
        kex::Lexer lexer(source, "<repl>");
        const auto tokens = lexer.tokenizeAll();
        return tokens.size() > 1 && tokens[0].type == kex::TokenType::LowerIdent &&
               tokens[1].type == kex::TokenType::Colon;
    } catch (const std::exception&) {
        return false;
    }
}

auto replSignatureName(const std::string& source) -> std::optional<std::string> {
    if (!replStartsWithSignature(source)) {
        return std::nullopt;
    }
    kex::Lexer lexer(source, "<repl>");
    kex::Parser parser(lexer.tokenizeAll(), "<repl>");
    const auto program = parser.parseProgram();
    if (!parser.diagnostics().empty() || program.items.size() != 1) {
        return std::nullopt;
    }
    const auto* signature =
        std::get_if<std::unique_ptr<kex::ast::TypeAnnotation>>(&program.items.front());
    return signature && *signature ? std::optional((*signature)->name) : std::nullopt;
}

auto replHasSignature(const ReplSignatures& signatures, const std::string& source) -> bool {
    return (source.rfind("let ", 0) == 0 || source.rfind("foul ", 0) == 0) &&
           signatures.contains(replDefinitionName(source));
}

auto replWithSignature(const ReplSignatures& signatures, const std::string& source) -> std::string {
    return replHasSignature(signatures, source)
               ? signatures.at(replDefinitionName(source)) + "\n" + source
               : source;
}

auto replAddClause(const std::string& stored, const std::string& source) -> ReplClauses {
    const auto head = replClauseHead(source);
    if (!head) {
        return {source, true};
    }
    // Substituted IN PLACE, never moved to the end: clause order is
    // match order, so hoisting a catch-all above a base case turns
    // `fact` into an infinite recursion.
    ReplClauses result;
    for (const auto& clause : splitReplClauses(stored, replBlockDepth)) {
        if (!result.source.empty()) {
            result.source += "\n";
        }
        if (replClauseHead(clause) == head) {
            result.source += source;
            result.replaced = true;
        } else {
            result.source += clause;
        }
    }
    if (!result.replaced) {
        if (!result.source.empty()) {
            result.source += "\n";
        }
        result.source += source;
    }
    return result;
}

// `let UPPER = expr` is a zero-arg CONSTANT definition, the same rule the
// parser applies (parser.cxx, "UpperIdent after `let`"): an uppercase name is
// a constant unless `(` or `{` follows it, which makes it a constructor or
// named-record destructuring pattern instead. Both REPLs classify a line
// before parsing it, and lumping every uppercase name in with the patterns
// left `let BYTE_REGEX = ...` bound to the constant's own zero-arg function
// (interpreter) or rejected outright (BEAM).
auto replIsUpperConstantBinding(const std::string& source, size_t off) -> bool {
    if (off == std::string::npos || off >= source.size()) {
        return false;
    }
    if (!kex::startsUppercase(std::string_view(source).substr(off))) {
        return false;
    }
    size_t end = off;
    while (end < source.size() && (kex::isNameByte(source[end]) || source[end] == '_')) {
        end++;
    }
    const auto next = source.find_first_not_of(" \t", end);
    if (next == std::string::npos) {
        return false;
    }
    return source[next] != '(' && source[next] != '{';
}

// An input with nothing to run: blank, or only comments (`# hello`). The
// REPLs skip it as they skip an empty line. Wrapped as an expression, a lone
// comment ate the wrapper's closing line on the BEAM REPL ("unexpected token:
// end") and evaluated to None on the tree-walk one.
auto replInputIsBlank(const std::string& source) -> bool {
    try {
        kex::Lexer lexer(source, "<repl>");
        for (const auto& token : lexer.tokenizeAll()) {
            if (token.type != kex::TokenType::Newline && token.type != kex::TokenType::Eof) {
                return false;
            }
        }
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

// `source` without what stands around its statement: `;` before and after it,
// and the comment that closes it (`1 + 2 ; # sum`): what follows its last token
// when that is `;`, blanks and a `#` comment. Anything else after
// the last token (a heredoc's body) keeps it whole, as does a lexer error.
auto replStatementAlone(const std::string& source) -> std::string {
    try {
        kex::Lexer lexer(source, "<repl>");
        int start = -1;
        int end = -1;
        for (const auto& token : lexer.tokenizeAll()) {
            if (token.type != kex::TokenType::Newline && token.type != kex::TokenType::Eof) {
                if (start < 0) {
                    start = token.location.startOffset;
                }
                end = token.location.endOffset;
            }
        }
        if (end < 0 || static_cast<size_t>(end) > source.size()) {
            return source;
        }
        // Only `;` and blanks are left off in front: a comment there keeps its
        // line.
        const auto lead = source.find_first_not_of(" \t;");
        const auto from = lead == static_cast<size_t>(start) ? lead : 0;
        const auto rest = source.find_first_not_of(" \t;", end);
        if (rest != std::string::npos) {
            if (source[rest] != '#') {
                return source.substr(from);
            }
            const auto lineEnd = source.find('\n', rest);
            if (lineEnd != std::string::npos &&
                source.find_first_not_of(" \t\r\n", lineEnd) != std::string::npos) {
                return source.substr(from);
            }
        }
        return source.substr(from, end - from);
    } catch (const std::exception&) {
        return source;
    }
}

// Readline preserves whitespace typed or pasted before the first token. Kex's
// parser accepts that indentation, but the REPL classifies definitions before
// parsing them; comparing the raw line against "let ", "using ", etc. made an
// indented definition fall through to expression lowering. Only indentation
// outside the first token is removed—continuation-line and literal contents
// remain untouched.
auto replTrimLeadingIndent(std::string source) -> std::string {
    const auto first = source.find_first_not_of(" \t");
    if (first == std::string::npos) {
        return {};
    }
    source.erase(0, first);
    return source;
}

// Blocks an input still has open, so a REPL keeps reading while it is
// positive: openers minus `end`s. An opener is a `do`, or an `if` that opens
// a statement (first on its line) or a value (`= if`): `if` takes no `do`,
// and its `end` closes it all the same. Counting `do` alone, a pasted
// `if` / `else` / `end` ran each branch as a statement of its own
// (kexhq/kex#718). Words in strings and comments, and members (`range.end`),
// are not keywords. Shared by the BEAM and the tree-walk REPL.
auto replBlockDepth(const std::string& source) -> int {
    int depth = 0;
    bool lineStart = true; // nothing but blanks yet on this line
    bool afterEquals = false;
    const auto endLine = [&] {
        afterEquals = false;
        lineStart = true;
    };
    for (size_t i = 0; i < source.size(); i++) {
        const char c = source[i];
        if (c == '\n') {
            endLine();
            continue;
        }
        if (c == '#') {
            while (i + 1 < source.size() && source[i + 1] != '\n') {
                i++;
            }
            continue;
        }
        // A Char literal: `'"'` opens no string.
        if (c == '\'') {
            const auto close =
                source.find('\'', i + (i + 1 < source.size() && source[i + 1] == '\\' ? 3 : 2));
            if (close != std::string::npos && close - i <= 4) {
                i = close;
            }
            lineStart = afterEquals = false;
            continue;
        }
        if (c == '"' || c == '`') {
            for (i++; i < source.size() && source[i] != c; i++) {
                if (source[i] == '\\') {
                    i++;
                }
            }
            lineStart = afterEquals = false;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r') {
            continue;
        }
        if (!kex::isNameByte(c) || (i > 0 && kex::isNameByte(source[i - 1]))) {
            afterEquals =
                c == '=' && (i + 1 >= source.size() || source[i + 1] != '=') &&
                (i == 0 || std::string_view("=!<>").find(source[i - 1]) == std::string_view::npos);
            lineStart = false;
            continue;
        }
        size_t length = 0;
        while (i + length < source.size() && kex::isNameByte(source[i + length])) {
            length++;
        }
        const auto word = std::string_view(source).substr(i, length);
        const bool member = i > 0 && source[i - 1] == '.';
        if (!member) {
            if (word == "do" || (word == "if" && (lineStart || afterEquals))) {
                depth++;
            } else if (word == "end") {
                depth--;
            }
        }
        lineStart = afterEquals = false;
        i += length - 1;
    }
    return depth;
}

#ifdef HAS_READLINE
#include <readline/history.h>
#include <readline/readline.h>

// Completion state — populated before the REPL loop, read by the C callback.

std::vector<std::string> g_completionMatches;

extern "C" {
// Display hook: strip the shared "Qualifier." prefix from every entry so the
// list shows just member names like `map` instead of `[123,1,123,123].map`.
static void kexDisplayMatches(char** matches, int num_matches, int /*max_length*/) {
    // matches[0] is readline's longest-common-prefix; find the last '.' in it
    // to determine how many characters to strip from every completion.
    size_t stripLen = 0;
    if (matches[0]) {
        std::string common(matches[0]);
        auto dot = common.rfind('.');
        if (dot != std::string::npos) {
            stripLen = dot + 1;
        }
    }

    if (stripLen == 0) {
        // No dot — let readline display normally via its own list formatter.
        rl_display_match_list(matches, num_matches, 0);
        rl_on_new_line();
        return;
    }

    // Build a temporary array of stripped names and call rl_display_match_list.
    std::vector<char*> stripped(num_matches + 2);
    stripped[0] = strdup(matches[0] + stripLen); // stripped common prefix
    int newMax = 0;
    for (int i = 1; i <= num_matches; i++) {
        const char* src = matches[i];
        size_t srcLen = std::strlen(src);
        const char* member = (srcLen > stripLen) ? src + stripLen : src;
        stripped[i] = strdup(member);
        int len = static_cast<int>(std::strlen(stripped[i]));
        if (len > newMax) {
            newMax = len;
        }
    }
    stripped[num_matches + 1] = nullptr;

    rl_display_match_list(stripped.data(), num_matches, newMax);

    for (int i = 0; i <= num_matches; i++) {
        free(stripped[i]);
    }
    rl_on_new_line();
}

static char* kexCompletionEntry(const char* /*text*/, int state) {
    if (state < static_cast<int>(g_completionMatches.size())) {
        return strdup(g_completionMatches[state].c_str());
    }
    return nullptr;
}
static char** kexCompletion(const char* text, int start, int end) {
    rl_attempted_completion_over = 1;
    rl_completion_suppress_append = 1; // no trailing space/quote after completion

    if (start == 0 && text[0] == '/') {
        g_completionMatches = kex::replCommandCompletions(text);
        return rl_completion_matches(text, kexCompletionEntry);
    }

    // readline's word starts at `start`; the completed word at `replaceFrom`
    // (after the dot of a member). Readline inserts whole words, so carry the
    // text between the two — `pa.` — in front of every match.
    const std::string fullLine(rl_line_buffer);
    // The code after `/type ` or `/help ` completes as it would on its own.
    const auto codeStart = kex::replCodeArgumentStart(fullLine);
    const size_t skip =
        codeStart == std::string::npos || codeStart > static_cast<size_t>(end) ? 0 : codeStart;
    const auto line = fullLine.substr(skip);
    auto completion = replCompleteAt(line, static_cast<size_t>(end) - skip, false);
    completion.replaceFrom += skip;
    const auto from = std::max(completion.replaceFrom, static_cast<size_t>(start));
    const auto lead =
        fullLine.substr(static_cast<size_t>(start), from - static_cast<size_t>(start));
    g_completionMatches.clear();
    for (const auto& match : completion.matches) {
        if (from == completion.replaceFrom) {
            g_completionMatches.push_back(lead + match);
        } else if (match.size() >= from - completion.replaceFrom) {
            g_completionMatches.push_back(match.substr(from - completion.replaceFrom));
        }
    }

    static bool debugCompl = (std::getenv("KEX_DEBUG_COMPLETE") != nullptr);
    if (debugCompl) {
        fprintf(
            stderr,
            "\n[complete] linebuf=%s start=%d end=%d text=%s"
            " -> qualifier=%s\n",
            rl_line_buffer, start, end, text, completion.qualifier.c_str());
        for (const auto& c : g_completionMatches) {
            fprintf(stderr, "  [match] %s\n", c.c_str());
        }
    }

    return rl_completion_matches(text, kexCompletionEntry);
}
} // extern "C"
#endif

// Set when the user abandons the line being typed (Esc Esc, or Ctrl-G). The
// REPL loops check it after every read so a half-typed block can be thrown
// away without evaluating it — previously the only ways out of a `...>`
// continuation were completing the block or killing the process.
bool g_replInputCancelled = false;

auto takeReplInputCancelled() -> bool {
    const bool cancelled = g_replInputCancelled;
    g_replInputCancelled = false;
    return cancelled;
}

#ifdef HAS_READLINE
// Esc alone cannot be bound: readline uses it as the meta prefix, so binding
// it would break arrow keys and every other escape sequence. Esc Esc is the
// usual answer, and Ctrl-G is readline's traditional abort.
auto replCancelInput(int, int) -> int {
    g_replInputCancelled = true;
    rl_replace_line("", 0);
    rl_done = 1;
    return 0;
}

auto bindReplCancelKeys() -> void {
    rl_bind_keyseq("\\e\\e", replCancelInput);
    rl_bind_key(7, replCancelInput); // Ctrl-G
}
#else
auto bindReplCancelKeys() -> void {}
#endif

// `--eval` source, one line at a time: the REPL reads these before it asks
// the terminal for anything, so a boot script is entered exactly as if it had
// been typed — multi-line blocks included (kexhq/kex#549).
std::deque<std::string> g_replScript;
// Whether the line just read came from `g_replScript`. An input that fails
// while booting ends the session instead of leaving a half-booted REPL.
bool g_replLineFromScript = false;
bool g_replScriptFailed = false;
// `--eval`: the session is the script alone (setReplScriptOnly).
bool g_replScriptOnly = false;

// Lines read ahead of the REPL by `peekReplLine`, served first.
std::deque<std::string> g_replReadAhead;

auto readLine(const std::string& prompt) -> std::pair<std::string, bool> {
    g_replInputCancelled = false;
    g_replLineFromScript = !g_replScript.empty();
    if (g_replLineFromScript) {
        auto line = std::move(g_replScript.front());
        g_replScript.pop_front();
        return {line, true};
    }
    if (g_replScriptOnly) {
        return {"", false};
    }
    if (!g_replReadAhead.empty()) {
        // Echoed as a line read from a pipe is, after its prompt.
        auto line = std::move(g_replReadAhead.front());
        g_replReadAhead.pop_front();
        std::cout << prompt << line << "\n";
        return {line, true};
    }
#ifdef HAS_READLINE
    char* input = readline(prompt.c_str());
    if (!input) {
        return {"", false};
    }
    std::string line(input);
    if (!line.empty() && !g_replInputCancelled) {
        add_history(input);
    }
    free(input);
    return {line, true};
#else
    std::cout << prompt;
    std::string line;
    if (!std::getline(std::cin, line)) {
        return {"", false};
    }
    return {line, true};
#endif
}

auto peekReplLine() -> std::optional<std::string> {
    if (!g_replScript.empty()) {
        return g_replScript.front();
    }
    // The program's stdin is its own: an `--eval` session never reads it.
    if (g_replScriptOnly) {
        return std::nullopt;
    }
    if (!g_replReadAhead.empty()) {
        return g_replReadAhead.front();
    }
#ifdef __EMSCRIPTEN__
    return std::nullopt;
#else
    // A terminal's next line has not been typed yet; a paste into one comes
    // whole, as one input (bracketed paste).
    if (isatty(STDIN_FILENO)) {
        return std::nullopt;
    }
    std::string line;
#ifdef HAS_READLINE
    // Byte by byte, as readline reads: a buffered read would take input
    // readline is still to see.
    char c = 0;
    bool any = false;
    while (::read(STDIN_FILENO, &c, 1) == 1) {
        any = true;
        if (c == '\n') {
            break;
        }
        line += c;
    }
    if (!any) {
        return std::nullopt;
    }
#else
    if (!std::getline(std::cin, line)) {
        return std::nullopt;
    }
#endif
    g_replReadAhead.push_back(line);
    return line;
#endif
}

auto replContinuesInput(const std::string& line) -> bool {
    const auto first = line.find_first_not_of(" \t");
    return first != std::string::npos && line[first] == '.' &&
           (first + 1 >= line.size() || line[first + 1] != '.');
}

auto replUnwrapMain(const std::string& source) -> std::optional<std::string> {
    const auto first = source.find_first_not_of(" \t\n");
    if (first == std::string::npos || source.compare(first, 4, "main") != 0) {
        return std::nullopt;
    }
    auto at = source.find_first_not_of(" \t", first + 4);
    if (at == std::string::npos || source.compare(at, 2, "do") != 0) {
        return std::nullopt;
    }
    at = source.find_first_not_of(" \t", at + 2);
    if (at == std::string::npos || source[at] != '\n') {
        return std::nullopt; // `main do |args|`, or a body on the `do` line
    }
    const auto last = source.find_last_not_of(" \t\n");
    if (last < 3 || source.compare(last - 2, 3, "end") != 0 || kex::isNameByte(source[last - 3])) {
        return std::nullopt;
    }
    auto body = source.substr(at + 1, last - 2 - (at + 1));
    if (replBlockDepth(body) != 0) {
        return std::nullopt;
    }
    return body;
}

// `source` with each `;` that ends a statement written as the line break the
// lexer reads it as, so statements on one line are told apart by their lines.
static auto replSeparatorsAsLines(std::string source) -> std::string {
    kex::Lexer lexer(source);
    for (const auto& token : lexer.tokenizeAll()) {
        const auto at = static_cast<size_t>(token.location.startOffset);
        if (token.type == kex::TokenType::Newline && at < source.size() && source[at] == ';') {
            source[at] = '\n';
        }
    }
    return source;
}

auto replSplitStatements(const std::string& input) -> std::vector<std::string> {
    std::string source;
    kex::ast::Program program;
    std::vector<kex::ParseDiagnostic> diagnostics;
    try {
        source = replSeparatorsAsLines(input);
        kex::Lexer lexer(source);
        kex::Parser parser(lexer.tokenizeAll());
        program = parser.parseProgram();
        diagnostics = parser.diagnostics();
    } catch (const std::exception&) {
        return {input};
    }
    // A pasted `main` beside statements is the REPL's own shape: every input
    // runs as main's. Any other error is reported on the input as a whole.
    for (const auto& diagnostic : diagnostics) {
        if (diagnostic.code != kex::diag::Code::DuplicateMain &&
            diagnostic.code != kex::diag::Code::StatementBesideMain) {
            return {input};
        }
    }
    // Where each input starts (a line) and whether it is a statement: a
    // definition after a definition joins it.
    std::vector<int> starts;
    bool lastStatement = false;
    bool anyStatement = false;
    for (const auto& item : program.items) {
        const bool statement = std::holds_alternative<std::unique_ptr<kex::ast::MainBlock>>(item);
        const int line = std::visit([](const auto& node) { return node->location.line; }, item);
        anyStatement = anyStatement || statement;
        if (starts.empty() || ((statement || lastStatement) && line > starts.back())) {
            starts.push_back(line);
        }
        lastStatement = statement;
    }
    if (!anyStatement || starts.size() < 2) {
        return {input};
    }
    std::vector<std::string> lines;
    for (size_t at = 0;;) {
        const auto newline = source.find('\n', at);
        lines.push_back(source.substr(at, newline - at));
        if (newline == std::string::npos) {
            break;
        }
        at = newline + 1;
    }
    std::vector<std::string> inputs;
    for (size_t i = 0; i < starts.size(); i++) {
        const auto from = static_cast<size_t>(starts[i] - 1);
        auto to = i + 1 < starts.size() ? static_cast<size_t>(starts[i + 1] - 1) : lines.size();
        std::string statement;
        for (size_t line = from; line < to && line < lines.size(); line++) {
            statement += (line == from ? "" : "\n") + lines[line];
        }
        // The comments and blank lines before the next input are no part of
        // this one; a line closing a string is, though it starts with `#`.
        while (true) {
            const auto newline = statement.rfind('\n');
            if (newline == std::string::npos) {
                break;
            }
            const auto last = statement.substr(newline + 1);
            const auto first = last.find_first_not_of(" \t\r");
            const auto kept = statement.substr(0, newline);
            if ((first != std::string::npos && last[first] != '#') || replHasOpenDelimiter(kept)) {
                break;
            }
            statement = kept;
        }
        // Read as typed: the REPL tells a binding by its first word.
        inputs.push_back(replTrimLeadingIndent(std::move(statement)));
    }
    return inputs;
}

auto replWithBindingName(const std::string& capability) -> std::string {
    std::string name = "__replWith_";
    for (char c : capability) {
        name += c == '.' ? '_' : c;
    }
    return name;
}

// A capability name as `/with` and `/without` take it: dotted, each part
// capitalized (`FS.File`).
auto isReplCapabilityName(const std::string& name) -> bool {
    if (name.empty()) {
        return false;
    }
    bool partStart = true;
    for (size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        if (partStart) {
            if (!kex::startsUppercase(std::string_view(name).substr(i))) {
                return false;
            }
            partStart = false;
        } else if (c == '.') {
            partStart = true;
        } else if (!kex::isNameByte(c)) {
            return false;
        }
    }
    return !partStart;
}

auto trimReplWords(const std::string& s) -> std::string {
    const auto start = s.find_first_not_of(" \t");
    if (start == std::string::npos) {
        return "";
    }
    const auto end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

// Handles `/with` and `/without`. Returns the input to go on with: empty when
// the command was handled here, or — for `/with Capability = value` — the
// hidden binding to evaluate, with `pending` set to the `with` to keep once it
// has been evaluated and checked.
auto handleReplWithCommand(
    const std::string& input,
    std::vector<ReplSessionWith>& withs,
    std::optional<ReplSessionWith>& pending) -> std::string {
    if (input == "/with") {
        if (withs.empty()) {
            std::cout << "  (no session with)\n";
        }
        for (const auto& with : withs) {
            std::cout << "  " << with.capability << " = " << with.value << "\n";
        }
        return "";
    }
    if (input.rfind("/without ", 0) == 0) {
        const auto capability = trimReplWords(input.substr(9));
        auto found = std::find_if(
            withs.begin(), withs.end(), [&](const auto& w) { return w.capability == capability; });
        if (found == withs.end()) {
            throw std::runtime_error("/without: no session with for `" + capability + "`");
        }
        withs.erase(found);
        std::cout << "  (without " << capability << ")\n";
        return "";
    }
    const auto rest = input.substr(6);
    const auto equals = rest.find('=');
    const auto capability =
        trimReplWords(equals == std::string::npos ? rest : rest.substr(0, equals));
    const auto value =
        equals == std::string::npos ? std::string() : trimReplWords(rest.substr(equals + 1));
    if (!isReplCapabilityName(capability) || value.empty()) {
        throw std::runtime_error("/with takes `Capability = value`, as `with` does");
    }
    pending = ReplSessionWith{capability, replWithBindingName(capability), value};
    return "let " + pending->binding + " = " + value;
}

// The `with` lines the session's inputs are entered inside, and their `end`s.
// `except` leaves out the capability being replaced: its hidden binding is
// what the input rebinds.
auto replWithOpen(const std::vector<ReplSessionWith>& withs, const std::string& except)
    -> std::string {
    std::string open;
    for (const auto& with : withs) {
        if (with.capability != except) {
            open += "  with " + with.capability + " = " + with.binding + " do\n";
        }
    }
    return open;
}

auto replWithClose(const std::vector<ReplSessionWith>& withs, const std::string& except)
    -> std::string {
    std::string close;
    for (const auto& with : withs) {
        if (with.capability != except) {
            close += "  end\n";
        }
    }
    return close;
}

// The input's own last statement in a REPL main block: inside the session's
// `with` wrappers, when there are any.
auto replLastStatement(const kex::ast::MainBlock& main) -> const kex::ast::Expr* {
    if (main.body.empty()) {
        return nullptr;
    }
    const kex::ast::Expr* last = main.body.back().get();
    while (last) {
        const auto* with = std::get_if<kex::ast::WithExpr>(&last->kind);
        if (!with || with->body.empty()) {
            break;
        }
        last = with->body.back().get();
    }
    return last;
}

// Offset of the `=` separating a binding's pattern from its right-hand side,
// or npos. Bracket depth keeps a `=` inside the pattern from matching, and the
// comparison operators (`==`, `!=`, `<=`, `>=`) and the arm arrow `=>` are
// skipped.
auto replBindingEqualsPos(const std::string& source, size_t from) -> size_t {
    int depth = 0;
    for (size_t i = from; i < source.size(); i++) {
        char c = source[i];
        if (c == '(' || c == '[' || c == '{') {
            depth++;
        } else if (c == ')' || c == ']' || c == '}') {
            depth--;
        } else if (c == '"' || c == '\'') { // skip a string/char literal
            char quote = c;
            for (i++; i < source.size() && source[i] != quote; i++) {
                if (source[i] == '\\') {
                    i++;
                }
            }
        } else if (c == '=' && depth == 0) {
            if (i + 1 < source.size() && (source[i + 1] == '=' || source[i + 1] == '>')) {
                i++;
                continue;
            }
            if (i > from && (source[i - 1] == '!' || source[i - 1] == '<' || source[i - 1] == '>' ||
                             source[i - 1] == ':')) {
                continue;
            }
            return i;
        }
    }
    return std::string::npos;
}

// Names bound by a REPL input's trailing `let`/`var`, or empty if it is
// not one.
auto replBoundNames(const std::string& source) -> std::vector<std::string> {
    std::vector<std::string> names;
    kex::Lexer lexer("main do\n" + source + "\nend\n");
    kex::Parser parser(lexer.tokenizeAll());
    auto program = parser.parseProgram();
    if (!parser.diagnostics().empty()) {
        return names;
    }
    for (const auto& item : program.items) {
        const auto* main = std::get_if<std::unique_ptr<kex::ast::MainBlock>>(&item);
        if (!main || !*main || (*main)->body.empty()) {
            continue;
        }
        const auto& kind = (*main)->body.back()->kind;
        if (const auto* binding = std::get_if<kex::ast::LetExpr>(&kind)) {
            if (binding->pattern) {
                collectPatternNames(*binding->pattern, names);
            }
        } else if (const auto* mutableBinding = std::get_if<kex::ast::VarExpr>(&kind)) {
            if (mutableBinding->pattern) {
                collectPatternNames(*mutableBinding->pattern, names);
            }
        }
    }
    return names;
}

// A line rebinding only SOME names of an earlier pattern (`var (i, j)`
// then `var j = 5`) cannot replay: the earlier line is atomic, so replaying
// it redeclares `j` while dropping it loses `i`. Report what to do instead
// before analysis fails later with a redeclare (PR #607 review).
auto throwIfPartialPatternRebind(
    const std::vector<std::string>& bound,
    const std::vector<std::pair<std::string, std::string>>& binds) -> void {
    if (bound.empty()) {
        return;
    }
    for (const auto& [_, line] : binds) {
        const auto prior = replBoundNames(line);
        if (prior.size() < 2) {
            continue;
        }
        std::string first;
        bool all = true;
        for (const auto& p : prior) {
            const bool rebound = std::find(bound.begin(), bound.end(), p) != bound.end();
            if (rebound && first.empty()) {
                first = p;
            }
            all = all && rebound;
        }
        if (!first.empty() && !all) {
            throw std::runtime_error(
                "cannot rebind '" + first +
                "' alone: re-enter the whole pattern to rebind a destructured name");
        }
    }
}

#ifdef HAS_READLINE
// The most lines the history keeps: the newest, as readline drops the oldest
// past it, so the file stops growing at this and loading it stays cheap.
constexpr int kReplHistoryLines = 1000;

// Loads the REPL history both REPLs share (~/.config/kex/history), so a
// session in one is recalled in the other; returns the file to save it to,
// "" when there is none to keep. Only lines typed at a terminal are history:
// input piped in (a test suite driving the REPL, `cat steps | kex -i`) was
// never typed, and recording it buried what the user typed under thousands of
// test inputs.
static auto loadReplHistory() -> std::string {
    const char* home = std::getenv("HOME");
    if (!home || !isatty(STDIN_FILENO)) {
        return "";
    }
    const auto directory = std::filesystem::path(home) / ".config" / "kex";
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    const auto file = (directory / "history").string();
    stifle_history(kReplHistoryLines);
    read_history(file.c_str());
    return file;
}
#endif

auto classifyReplInput(const std::string& source) -> ReplInput {
    bool isFuncDef = false;
    bool isLocalLet = false;
    bool isMutableLet = false;
    std::string letVarName;
    std::vector<std::string> patternLetNames;
    {
        size_t off = std::string::npos;
        if (source.rfind("let ", 0) == 0) {
            off = 4;
        } else if (source.rfind("foul ", 0) == 0) {
            off = 5;
        }
        // `var x = v` is a binding, never a definition — a mutable one, so it
        // takes the local-binding path rather than being wrapped as an
        // expression (which lowered `IO.inspect(var x = v)` and failed).
        else if (source.rfind("var ", 0) == 0) {
            isMutableLet = true;
        }
        // A destructuring `let` binds the pattern's variables; it does not
        // define a function. `let Just(x) = ...` must not define `Just`, and
        // `let (a, b) = ...` must not be read as the `name(params)` shape —
        // without the pattern openers here it matched "paren before =" and the
        // REPL announced "defined", binding nothing. Function names are
        // lowercase identifiers, so an uppercase initial or a `(`/`[`/`{`
        // opener rules the definition reading out. Getting this wrong also
        // kept the binding as a top-level definition that was re-evaluated
        // later in a scope where the right-hand side's locals were gone
        // ("Undefined identifier: a").
        const char patternLead =
            (off != std::string::npos && off < source.size()) ? source[off] : '\0';
        const bool upperConstant = replIsUpperConstantBinding(source, off);
        const bool destructuringPattern =
            !upperConstant &&
            ((patternLead != '\0' && kex::startsUppercase(std::string_view(source).substr(off))) ||
             patternLead == '(' || patternLead == '[' || patternLead == '{');
        if (upperConstant) {
            isFuncDef = true;
        } else if (destructuringPattern) {
            // `let Just(x) = ...` binds through the pattern; persist each name.
            patternLetNames = replBoundNames(source);
            isLocalLet = !patternLetNames.empty();
            if (!isLocalLet) {
                isFuncDef = true;
            }
        } else if (off != std::string::npos) {
            auto parenPos = source.find('(', off);
            // Not a bare find('='): the `=>` of a receive or match arm in a
            // `let name do ... end` body read as a binding, so the 0-arity
            // definition became a local holding a lambda — which turned into a
            // badfun once the session module had been reloaded twice.
            auto eqPos = replBindingEqualsPos(source, off);
            size_t nameEnd = off;
            while (nameEnd < source.size() &&
                   (kex::isNameByte(source[nameEnd]) || source[nameEnd] == '_' ||
                    source[nameEnd] == '?' || source[nameEnd] == '!')) {
                nameEnd++;
            }
            const auto afterName = source.find_first_not_of(" \t", nameEnd);
            const bool doBody =
                afterName != std::string::npos && source.compare(afterName, 2, "do") == 0 &&
                (afterName + 2 == source.size() || !kex::isNameByte(source[afterName + 2]));
            // `let nice -> String = "nice"` declares a function, as it does in a
            // file, where naming it bare calls it. Taken for a binding, it held
            // the function as a value, and `nice` echoed `<function>`.
            const bool resultAnnotation =
                afterName != std::string::npos && source.compare(afterName, 2, "->") == 0;
            if (doBody || resultAnnotation) {
                eqPos = std::string::npos;
            }
            bool hasParenBeforeEq =
                parenPos != std::string::npos && (eqPos == std::string::npos || parenPos < eqPos);
            if (hasParenBeforeEq) {
                isFuncDef = true;
            } else if (eqPos != std::string::npos) {
                isLocalLet = true;
                size_t i = off;
                while (i < source.size() && (kex::isNameByte(source[i]) || source[i] == '_')) {
                    i++;
                }
                letVarName = source.substr(off, i - off);
            } else {
                isFuncDef = true; // 0-arity function def
            }
        }
        if (isMutableLet) {
            const char lead = 4 < source.size() ? source[4] : '\0';
            const bool patternForm =
                lead == '(' || lead == '[' || lead == '{' ||
                (lead != '\0' && kex::startsUppercase(std::string_view(source).substr(4)));
            if (patternForm) {
                // `var (i, j) = ...` binds through its pattern like `let` does;
                // replayed per-name as `var` below (kexhq/kex#602).
                patternLetNames = replBoundNames(source);
                isLocalLet = !patternLetNames.empty();
            } else {
                size_t i = 4;
                while (i < source.size() && (kex::isNameByte(source[i]) || source[i] == '_')) {
                    i++;
                }
                letVarName = source.substr(4, i - 4);
                isLocalLet = !letVarName.empty() && source.find('=', i) != std::string::npos;
            }
            isMutableLet = isLocalLet;
        }
    }
    if (source.rfind("module ", 0) == 0 || source.rfind("type ", 0) == 0 ||
        source.rfind("record ", 0) == 0 || source.rfind("make ", 0) == 0 ||
        source.rfind("serving ", 0) == 0 || source.rfind("using ", 0) == 0 ||
        isReplCompiledBlock(source) || replStartsWithSignature(source)) {
        isFuncDef = true;
    }

    if (source.rfind("foul module ", 0) == 0) {
        isFuncDef = true;
    }
    return {isFuncDef, isLocalLet, isMutableLet, letVarName, patternLetNames};
}

auto queueReplScriptLine(const std::string& line) -> void {
    g_replScript.push_back(line);
}

auto setReplScriptOnly(bool on) -> void {
    g_replScriptOnly = on;
}

auto replScriptOnly() -> bool {
    return g_replScriptOnly;
}

auto refuseReplCommandInScript(const std::string& input) -> bool {
    if (!g_replScriptOnly || input.empty() || input[0] != '/') {
        return false;
    }
    const auto word = input.substr(0, input.find_first_of(" \t"));
    std::cerr << "error: " << word << " is a REPL command; --eval takes Kex code only\n";
    g_replScriptFailed = true;
    return true;
}

// Tab completion and the cancel keys on readline's line editor, as both REPLs
// set them up.
static auto installReplLineEditing() -> void {
#ifdef HAS_READLINE
    rl_attempted_completion_function = kexCompletion;
    rl_completion_display_matches_hook = kexDisplayMatches;
    // Exclude '.' so "IO.pr<TAB>" is one token; exclude '"' so readline
    // never treats string literals as quoted words (which would cause it to
    // call a NULL dequoting function → segfault and add a stray close-quote).
    rl_completer_word_break_characters = (char*)" \t\n\\@$><=;|&{(";
    // No quote characters: our completions can contain '"' and we don't want
    // readline's quoting machinery to touch them.
    rl_completer_quote_characters = (char*)"";
    bindReplCancelKeys();
#endif
}

auto startReplInput(ReplCompletionBase& base, bool withPrelude) -> std::string {
    base.withPrelude = withPrelude;
    g_replCompletionBase = &base;
    if (g_replScriptOnly) {
        return "";
    }
    startReplRootModuleScan();
    installReplLineEditing();
#ifdef HAS_READLINE
    return loadReplHistory();
#else
    return "";
#endif
}

auto saveReplHistory(const std::string& file) -> void {
#ifdef HAS_READLINE
    if (!file.empty()) {
        write_history(file.c_str());
    }
#else
    (void)file;
#endif
}
