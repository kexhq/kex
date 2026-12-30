#include "expand.hxx"

#include "reify.hxx"
#include "../common/string_utils.hxx"
#include "../ast/clone.hxx"
#include "../ast/function_groups.hxx"
#include "../ast/type_splices.hxx"
#include "../common/build_args.hxx"
#include "../common/digest.hxx"
#include "../common/mangle.hxx"
#include "../common/prelude_loader.hxx"
#include "../common/runtime_dir.hxx"
#include "../common/type_def_utils.hxx"
#include "../common/well_known.hxx"
#include "../hir/compile_time.hxx"
#include "../interpreter/evaluator.hxx"
#include "../interpreter/value.hxx"
#include "../lexer/lexer.hxx"
#include "../module/discovery.hxx"
#include "../module/resolver.hxx"
#include "../module/shadowing.hxx"
#include "../parser/parser.hxx"
#include "../semantic/resolve_core.hxx"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cctype>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <random>
#include <regex>
#include <iterator>
#include <memory>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace kex::compiled {

auto effectiveModuleRoots(const std::vector<std::string>& roots) -> std::vector<std::string> {
    auto effective = roots;
    for (auto& root : kex::standardLibraryModuleRoots()) {
        if (std::find(effective.begin(), effective.end(), root) == effective.end()) {
            effective.push_back(std::move(root));
        }
    }
    return effective;
}

namespace {
// The template-scan cache settings of an expansion that has none of its own.
auto defaultScanCache() -> ExpandOptions& {
    static ExpandOptions defaults;
    return defaults;
}
// Whether collapses are kept and reused (setReuseCollapses).
auto reuseCollapses() -> bool& {
    static bool reuse = false;
    return reuse;
}
} // namespace

auto setDefaultScanCache(std::filesystem::path root, std::string toolchainKey) -> void {
    defaultScanCache().scanCache = std::move(root);
    defaultScanCache().toolchainKey = std::move(toolchainKey);
}

auto setReuseCollapses(bool reuse) -> void {
    reuseCollapses() = reuse;
}

namespace {
thread_local DependencyRecorder* innermostRecorder = nullptr;
} // namespace

DependencyRecorder::DependencyRecorder() : m_outer(innermostRecorder) {
    innermostRecorder = this;
}

DependencyRecorder::~DependencyRecorder() {
    innermostRecorder = m_outer;
}

auto DependencyRecorder::current() -> DependencyRecorder* {
    return innermostRecorder;
}

auto recordingDependencies() -> bool {
    return innermostRecorder != nullptr;
}

// Every live recorder gets it, innermost first. One that already has it got
// it together with all of those outside it, so the walk stops there.
auto noteDependency(const std::string& path) -> void {
    if (!innermostRecorder || path.empty()) {
        return;
    }
    std::error_code ec;
    auto canonical = std::filesystem::weakly_canonical(path, ec).string();
    if (ec) {
        canonical = path;
    }
    for (auto* recorder = innermostRecorder; recorder; recorder = recorder->m_outer) {
        if (!recorder->m_files.insert(canonical).second) {
            break;
        }
    }
}

auto noteDependencies(const std::set<std::string>& paths) -> void {
    if (!innermostRecorder) {
        return;
    }
    for (const auto& path : paths) {
        for (auto* recorder = innermostRecorder; recorder; recorder = recorder->m_outer) {
            if (!recorder->m_files.insert(path).second) {
                break;
            }
        }
    }
}

auto sandboxTimings() -> SandboxTimings& {
    static SandboxTimings timings;
    return timings;
}

namespace {

// Times one sandbox's start (constructing it and whatever `start` loads into
// it) apart from what it is then asked to evaluate (sandboxTimings).
struct SandboxClock {
    using Clock = std::chrono::steady_clock;
    Clock::time_point began = Clock::now();
    auto started() -> void {
        auto& timings = sandboxTimings();
        ++timings.started;
        const auto now = Clock::now();
        timings.startup += now - began;
        began = now;
    }
    ~SandboxClock() {
        sandboxTimings().evaluation += Clock::now() - began;
    }
};

auto addError(
    std::vector<semantic::Diagnostic>& diagnostics,
    const SourceLocation& location,
    diag::Code code,
    diag::Args args = {}) -> void {
    diagnostics.push_back(
        semantic::makeDiagnostic(
            semantic::Diagnostic::Level::Error, code, location, std::move(args)));
}

// A piece of a template that did not parse. The parser's diagnostic is
// reported with its own code, at the template's place, and a note says which
// piece of the template it was.
auto addTemplateParseError(
    std::vector<semantic::Diagnostic>& diagnostics,
    const SourceLocation& blame,
    const ParseDiagnostic& parsed,
    const std::string& context) -> void {
    auto diagnostic = semantic::makeDiagnostic(
        semantic::Diagnostic::Level::Error, parsed.code, blame, parsed.args);
    diagnostic.notes.push_back({blame, context});
    diagnostics.push_back(std::move(diagnostic));
}

// A compile-time constant left in the program with no literal form.
auto addNotInlinable(
    std::vector<semantic::Diagnostic>& diagnostics, const std::string& name, ReifyFailure why)
    -> void {
    if (why.code == diag::Code::None) {
        addError(diagnostics, SourceLocation{}, diag::Code::ConstantNotInlinable, {{"name", name}});
        return;
    }
    why.args.insert(why.args.begin(), {"name", name});
    addError(diagnostics, SourceLocation{}, why.code, std::move(why.args));
}

// Why a template's scan failed: the diagnostic that reports it.
struct ScanFailure {
    diag::Code code = diag::Code::None;
    diag::Args args;
};

using Constants = std::unordered_map<std::string, interpreter::ValuePtr>;
using ScopedConstants = std::unordered_map<std::string, Constants>;

auto qualifiedName(const std::string& scope, const std::string& name) -> std::string {
    return kex::mangle::qualify(scope, name);
}

// Stable identity for a generation template, whichever declaration shape it
// holds. Used to map a template back to the scope that declared it.
auto templateId(const ast::GeneratedTemplate& tmpl) -> const void* {
    return std::visit([](const auto& held) -> const void* { return held.get(); }, tmpl);
}

// ---------------------------------------------------------------------------
// Use-site substitution
//
// Replaces every reference to a compile-time constant with its value, reified
// as a literal. This is what makes the constant free: without it each use
// compiles to `apply 'NAME'/0()`, a call into a nullary function that also has
// to be exported.
//
// A fresh literal is built per use site (rather than cloning one AST) so each
// carries its own source location, and so no node is ever shared.
// ---------------------------------------------------------------------------

// The names the `using`s in scope bring in of modules' `compiled` constants,
// each with what it stands for. A name of anything else is not in it.
struct BareNames {
    struct Constant {
        interpreter::ValuePtr value;
        // For a module of this very file, whose constants are not evaluated
        // yet: the module, and no value. The name is written out in full
        // instead (`Own.LIMIT`), and substituted with the file's own.
        std::vector<std::string> ownModule;
        // The two modules it could be of, when it could be of two.
        std::string first;
        std::string second;
    };
    std::map<std::string, Constant> constants;
};

struct Substituter {
    const Constants& constants;
    std::vector<semantic::Diagnostic>& diagnostics;
    // Names that could not be reified: left as references so the program still
    // has something to resolve, and their definitions are kept.
    std::vector<std::string> failed;
    // Names still referenced after the walk. A definition is only dropped when
    // nothing refers to it any more, so a node kind this walk fails to reach
    // degrades to today's behaviour instead of an undefined name.
    std::vector<std::string> remaining;
    // Notified for each `let %name(...)` encountered. Used before evaluation to
    // learn which scope a template belongs to, so its generated declarations
    // land in the module that declared them rather than at top level.
    std::function<void(const ast::GeneratedDecl&)> onGenerated;
    // Consulted for every expression slot before anything else. Returning true
    // CLAIMS the slot: the walk neither substitutes nor descends into it.
    // Chain collapse uses this — it replaces a whole call chain, so rewriting
    // the parts underneath would be wasted work at best.
    std::function<bool(ast::ExprPtr&)> onSlot;
    // Runtime bindings with the same spelling as a compiled constant hide it
    // in their lexical scope. Substitution must follow the language's scope,
    // not merely perform a global textual replacement.
    std::unordered_set<std::string> shadowed;
    // Declared record field order, so a reified record is written in the order
    // its declaration gives — which on BEAM is its tuple layout. Empty until
    // the sandbox has run and can report it.
    ReifyContext reify;
    // Constants owned by modules, used to replace `A.X` as a whole. Bare-name
    // substitution alone cannot see that `X` is encoded as a DotCall name.
    const ScopedConstants* scoped = nullptr;
    // A second reason to pre-split an interpolated string, beyond "it mentions
    // a constant". Chain collapse needs one: a chain written straight inside
    // `"${...}"` is raw text here, so the walk would never reach it.
    std::function<bool(const std::string&)> alsoSplit;
    // The module whose bodies are walked, as a full path (`M.Own`). A
    // qualifier is read from there outward, as the checker reads it:
    // `Own.CS` in `module M.Own` is `M.Own.CS` (kexhq/kex#1437).
    std::string scope;
    // What a `using` written inside a body has in scope with it, for the rest
    // of that body (or its own block): the innermost is last, and whole.
    std::function<BareNames(ast::UsingExpr&)> onUsing;
    std::vector<BareNames> opened;
    // Whether a name was reported as one of two modules'.
    bool isAmbiguous = false;
    // Whether `name` names a module here. A call's receiver is one before it
    // is an imported constant: `Users.count` under a `using` of a module with
    // a constant `Users`.
    std::function<bool(const std::string&)> namesModule;

    // What a `using` makes of a bare `name`, or null.
    auto importedConstant(const std::string& name) const -> const BareNames::Constant* {
        if (opened.empty() || shadowed.count(name)) {
            return nullptr;
        }
        const auto found = opened.back().constants.find(name);
        return found == opened.back().constants.end() ? nullptr : &found->second;
    }

    // Puts what `constant` stands for in `slot`; whether it is a literal.
    auto
    writeImported(ast::ExprPtr& slot, const std::string& name, const BareNames::Constant& constant)
        -> void {
        if (!constant.second.empty()) {
            addError(
                diagnostics, slot->location, diag::Code::AmbiguousImportedName,
                {{"name", name}, {"first", constant.first}, {"second", constant.second}});
            isAmbiguous = true;
            return;
        }
        if (constant.value) {
            std::string why;
            if (auto literal = valueToLiteral(constant.value, slot->location, why, reify)) {
                slot = std::move(literal);
            } else {
                remaining.push_back(name);
            }
            return;
        }
        ast::ExprPtr path;
        const auto step = [&](const std::string& part) {
            auto next = std::make_unique<ast::Expr>();
            next->location = slot->location;
            if (path) {
                ast::DotCall member;
                member.receiver = std::move(path);
                member.name = part;
                next->kind = std::move(member);
            } else {
                next->kind = ast::UpperIdentifier{part};
            }
            path = std::move(next);
        };
        for (const auto& part : constant.ownModule) {
            step(part);
        }
        step(name);
        slot = std::move(path);
    }

    // The module a written qualifier names, with its constants: the
    // innermost of `scope.owner`, then each enclosing module's, then `owner`
    // as it is.
    auto scopeNamed(const std::string& owner) const -> ScopedConstants::const_iterator {
        for (auto from = scope;; from = kex::mangle::scopeOf(from)) {
            if (const auto found = scoped->find(qualifiedName(from, owner));
                found != scoped->end() || from.empty()) {
                return found;
            }
        }
    }

    auto nameOf(const ast::Expr& expr) -> const std::string* {
        if (const auto* upper = std::get_if<ast::UpperIdentifier>(&expr.kind)) {
            return &upper->name;
        }
        if (const auto* lower = std::get_if<ast::Identifier>(&expr.kind)) {
            return &lower->name;
        }
        return nullptr;
    }

    auto qualifierPath(const ast::Expr& expr, std::string& out) const -> bool {
        if (const auto* upper = std::get_if<ast::UpperIdentifier>(&expr.kind)) {
            out = upper->name;
            return true;
        }
        const auto* call = std::get_if<ast::DotCall>(&expr.kind);
        if (!call || !call->receiver || !call->args.empty() || !call->namedArgs.empty() ||
            call->block || call->parenthesized) {
            return false;
        }
        if (!qualifierPath(*call->receiver, out)) {
            return false;
        }
        out += "." + call->name;
        return true;
    }

    auto substitute(ast::ExprPtr& slot) -> void {
        if (!slot) {
            return;
        }
        if (onSlot && onSlot(slot)) {
            return;
        }
        if (scoped) {
            if (const auto* call = std::get_if<ast::DotCall>(&slot->kind);
                call && call->receiver && call->args.empty() && call->namedArgs.empty() &&
                !call->block) {
                std::string owner;
                if (qualifierPath(*call->receiver, owner)) {
                    if (const auto named = scopeNamed(owner); named != scoped->end()) {
                        auto found = named->second.find(call->name);
                        if (found != named->second.end()) {
                            std::string why;
                            auto literal =
                                valueToLiteral(found->second, slot->location, why, reify);
                            if (literal) {
                                slot = std::move(literal);
                                return;
                            }
                            remaining.push_back(qualifiedName(named->first, call->name));
                            return;
                        }
                    }
                }
            }
        }
        if (const auto* name = nameOf(*slot)) {
            if (const auto* constant = importedConstant(*name)) {
                writeImported(slot, *name, *constant);
                return;
            }
            const auto found = constants.find(*name);
            if (found != constants.end() && !shadowed.count(*name)) {
                std::string why;
                auto literal = valueToLiteral(found->second, slot->location, why, reify);
                if (literal) {
                    slot = std::move(literal);
                    return;
                }
                remaining.push_back(*name);
                return;
            }
        }
        walkChildren(*slot);
    }

    auto each(std::vector<ast::ExprPtr>& list) -> void {
        for (auto& item : list) {
            substitute(item);
        }
    }

    auto patternNames(const ast::Pattern& pattern, std::vector<std::string>& names) -> void {
        std::visit(
            [&](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, ast::VarPattern>) {
                    if (node.name != "_") {
                        names.push_back(node.name);
                    }
                } else if constexpr (std::is_same_v<T, ast::ThisPattern>) {
                    if (node.inner) {
                        patternNames(*node.inner, names);
                    }
                } else if constexpr (std::is_same_v<T, ast::ConstructorPattern>) {
                    for (const auto& arg : node.args) {
                        if (arg) {
                            patternNames(*arg, names);
                        }
                    }
                } else if constexpr (std::is_same_v<T, ast::RecordPattern>) {
                    for (const auto& field : node.fields) {
                        if (field.pattern) {
                            patternNames(**field.pattern, names);
                        } else {
                            names.push_back(field.name);
                        }
                    }
                } else if constexpr (std::is_same_v<T, ast::ListPattern>) {
                    for (const auto& element : node.elements) {
                        if (element) {
                            patternNames(*element, names);
                        }
                    }
                    if (node.rest) {
                        patternNames(**node.rest, names);
                    }
                } else if constexpr (std::is_same_v<T, ast::TuplePattern>) {
                    for (const auto& element : node.elements) {
                        if (element) {
                            patternNames(*element, names);
                        }
                    }
                } else if constexpr (std::is_same_v<T, ast::RangePattern>) {
                    if (node.start) {
                        patternNames(*node.start, names);
                    }
                    if (node.end) {
                        patternNames(*node.end, names);
                    }
                }
            },
            pattern.kind);
    }

    template <typename F>
    auto inScope(const std::vector<std::string>& names, F&& fn) -> void {
        std::vector<std::string> added;
        for (const auto& name : names) {
            if (shadowed.insert(name).second) {
                added.push_back(name);
            }
        }
        fn();
        for (const auto& name : added) {
            shadowed.erase(name);
        }
    }

    auto body(std::vector<ast::ExprPtr>& expressions) -> void {
        std::vector<std::string> locals;
        const auto outerUsings = opened.size();
        inScope(locals, [&] {
            for (auto& expression : expressions) {
                auto* use = expression ? std::get_if<ast::UsingExpr>(&expression->kind) : nullptr;
                if (use && onUsing) {
                    opened.push_back(onUsing(*use));
                    const bool block = !use->body.empty();
                    substitute(expression);
                    if (block) {
                        opened.pop_back();
                    }
                    continue;
                }
                substitute(expression);
                if (!expression) {
                    continue;
                }
                if (auto* let = std::get_if<ast::LetExpr>(&expression->kind)) {
                    std::vector<std::string> names;
                    if (let->pattern) {
                        patternNames(*let->pattern, names);
                    }
                    for (const auto& name : names) {
                        if (shadowed.insert(name).second) {
                            locals.push_back(name);
                        }
                    }
                } else if (auto* var = std::get_if<ast::VarExpr>(&expression->kind)) {
                    std::vector<std::string> names;
                    if (var->pattern) {
                        patternNames(*var->pattern, names);
                    }
                    for (const auto& name : names) {
                        if (shadowed.insert(name).second) {
                            locals.push_back(name);
                        }
                    }
                }
            }
        });
        for (const auto& name : locals) {
            shadowed.erase(name);
        }
        opened.resize(outerUsings);
    }
    auto each(std::optional<ast::ExprPtr>& slot) -> void {
        if (slot) {
            substitute(*slot);
        }
    }
    auto each(std::vector<std::pair<std::string, ast::ExprPtr>>& list) -> void {
        for (auto& [_, item] : list) {
            substitute(item);
        }
    }
    auto each(std::vector<ast::RecordEntry>& list) -> void {
        for (auto& entry : list) {
            substitute(entry.value);
        }
    }
    // `LIMIT =>`: the value the constant has, as a literal where it is one.
    auto inPattern(ast::PatternPtr& slot) -> void {
        if (!slot) {
            return;
        }
        ast::PatternPtr replaced;
        std::visit(
            [&](auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, ast::ConstructorPattern>) {
                    if (node.value && !node.isExpanded) {
                        const auto* written = node.value.get();
                        substitute(node.value);
                        // Not one written out in full, for the file's own
                        // constants to replace.
                        if (node.value.get() != written &&
                            !std::holds_alternative<ast::DotCall>(node.value->kind)) {
                            node.isExpanded = true;
                            replaced = literalPattern(*node.value, slot->location);
                        }
                    }
                    for (auto& arg : node.args) {
                        inPattern(arg);
                    }
                } else if constexpr (std::is_same_v<T, ast::ThisPattern>) {
                    inPattern(node.inner);
                } else if constexpr (std::is_same_v<T, ast::RecordPattern>) {
                    for (auto& field : node.fields) {
                        if (field.pattern) {
                            inPattern(*field.pattern);
                        }
                    }
                } else if constexpr (
                    std::is_same_v<T, ast::ListPattern> || std::is_same_v<T, ast::TuplePattern>) {
                    for (auto& element : node.elements) {
                        inPattern(element);
                    }
                    if constexpr (std::is_same_v<T, ast::ListPattern>) {
                        if (node.rest) {
                            inPattern(*node.rest);
                        }
                    }
                } else if constexpr (std::is_same_v<T, ast::RangePattern>) {
                    inPattern(node.start);
                    inPattern(node.end);
                }
            },
            slot->kind);
        if (replaced) {
            slot = std::move(replaced);
        }
    }

    // `value` as the pattern that is the same literal or constructor, or null.
    static auto literalPattern(const ast::Expr& value, const SourceLocation& at)
        -> ast::PatternPtr {
        auto pattern = std::make_unique<ast::Pattern>();
        pattern->location = at;
        const auto literal = [&](TokenType type, std::string text) {
            Token token;
            token.type = type;
            token.value = std::move(text);
            token.location = at;
            pattern->kind = ast::LiteralPattern{std::move(token)};
        };
        if (const auto* integer = std::get_if<ast::IntLiteral>(&value.kind)) {
            literal(TokenType::Integer, integer->value);
        } else if (const auto* number = std::get_if<ast::FloatLiteral>(&value.kind)) {
            literal(TokenType::Float, number->value);
        } else if (const auto* flag = std::get_if<ast::BoolLiteral>(&value.kind)) {
            literal(
                flag->value ? TokenType::True : TokenType::False, flag->value ? "true" : "false");
        } else if (const auto* atom = std::get_if<ast::AtomLiteral>(&value.kind)) {
            literal(TokenType::Atom, atom->name);
        } else if (const auto* letter = std::get_if<ast::CharLiteral>(&value.kind)) {
            literal(TokenType::Char, utf8::encode(letter->value));
        } else if (const auto* text = std::get_if<ast::StringLiteral>(&value.kind);
                   text && text->values.empty() && !text->interpolating) {
            literal(TokenType::String, text->value);
        } else if (const auto* name = std::get_if<ast::UpperIdentifier>(&value.kind);
                   name && name->name.find('.') == std::string::npos) {
            auto read = std::make_unique<ast::Expr>();
            read->location = at;
            read->kind = ast::UpperIdentifier{name->name};
            pattern->kind = ast::ConstructorPattern{name->name, {}, {}, std::move(read)};
        } else {
            return nullptr;
        }
        return pattern;
    }

    auto each(std::vector<ast::MatchClause>& clauses) -> void {
        for (auto& clause : clauses) {
            for (auto& pattern : clause.patterns) {
                inPattern(pattern);
            }
            // What the clause binds hides a constant of that name.
            std::vector<std::string> names;
            for (const auto& pattern : clause.patterns) {
                if (pattern) {
                    patternNames(*pattern, names);
                }
            }
            inScope(names, [&] {
                if (clause.guard) {
                    substitute(*clause.guard);
                }
                substitute(clause.body);
            });
        }
    }
    auto each(ast::RescueBlock& rescue) -> void {
        each(rescue.clauses);
        each(rescue.catchAllBody);
        substitute(rescue.inlineReturnExpr);
    }

    // Stamp `at` onto a subtree wholesale, reusing this walk for its
    // traversal — onSlot returns false, so it marks and keeps descending.
    //
    // Column-accurate locations inside an interpolation would need the lexer
    // to track the offset of each `${`, which it does not; the enclosing
    // string's position is both honest and useful, where `<stdin>:1:1` is
    // neither.
    auto reanchor(ast::ExprPtr& root, const SourceLocation& at) -> void {
        Constants none;
        std::vector<semantic::Diagnostic> sink;
        Substituter stamp{none, sink, {}, {}, {}};
        stamp.onSlot = [&at](ast::ExprPtr& slot) {
            if (slot) {
                slot->location = at;
            }
            return false;
        };
        stamp.substitute(root);
    }

    // A plain `"...${x}..."` keeps its interpolations as RAW TEXT: the parser
    // leaves parts/values empty and the evaluator re-parses `${...}` at
    // runtime (see the StringLiteral case in Evaluator::eval). Such a string
    // has no child nodes, so a use of a constant inside one is invisible to
    // the walk. Pre-split it into parts/values — the form the evaluator
    // already prefers — so the reference becomes a real node we can replace.
    //
    // Only done for strings that actually mention a constant, so programs
    // without compiled constants keep the existing lazy path untouched.
    auto splitInterpolation(ast::StringLiteral& literal, const SourceLocation& at) -> void {
        if (!literal.interpolating || !literal.parts.empty()) {
            return;
        }
        const std::string& text = literal.value;
        const auto mentionedIn = [&](const auto& named) {
            return std::any_of(named.begin(), named.end(), [&](const auto& constant) {
                return text.find(constant.first) != std::string::npos;
            });
        };
        const bool mentions =
            mentionedIn(constants) || (!opened.empty() && mentionedIn(opened.back().constants));
        if (!mentions && !(alsoSplit && alsoSplit(text))) {
            return;
        }

        std::vector<std::string> parts;
        std::vector<ast::ExprPtr> values;
        std::string current;
        for (std::size_t i = 0; i < text.size();) {
            if (i + 1 < text.size() && text[i] == '$' && text[i + 1] == '{') {
                i += 2;
                std::string inner;
                int depth = 1;
                while (i < text.size() && depth > 0) {
                    if (text[i] == '{') {
                        depth++;
                    } else if (text[i] == '}') {
                        depth--;
                        if (!depth) {
                            break;
                        }
                    }
                    inner += text[i++];
                }
                if (i < text.size()) {
                    i++; // closing brace
                }
                Lexer lexer(inner);
                Parser parser(lexer.tokenizeAll());
                auto parsed = parser.parseExpr();
                if (!parser.diagnostics().empty() || !parsed) {
                    // Not parseable here — leave the whole literal alone and
                    // let the runtime path report it, exactly as today.
                    return;
                }
                // The mini-parser starts from a fresh Lexer, so everything it
                // produces claims `<stdin>:1:N`. Re-anchor it to where the
                // string actually is, or every diagnostic and every
                // `--collapse-report` line about an interpolated expression
                // points at a file that does not exist.
                reanchor(parsed, at);
                parts.push_back(current);
                current.clear();
                values.push_back(std::move(parsed));
                continue;
            }
            current += text[i++];
        }
        parts.push_back(current);
        literal.parts = std::move(parts);
        literal.values = std::move(values);
    }

    auto walkChildren(ast::Expr& expr) -> void {
        std::visit(
            [&](auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, ast::StringLiteral>) {
                    splitInterpolation(node, expr.location);
                    each(node.values);
                } else if constexpr (std::is_same_v<T, ast::TaggedLiteral>) {
                    each(node.values);
                } else if constexpr (std::is_same_v<T, ast::GeneratedDecl>) {
                    if (onGenerated) {
                        onGenerated(node);
                    }
                    substitute(node.name);
                } else if constexpr (std::is_same_v<T, ast::DotCall>) {
                    const auto* owner =
                        node.receiver ? std::get_if<ast::UpperIdentifier>(&node.receiver->kind)
                                      : nullptr;
                    if (!owner || !namesModule || !importedConstant(owner->name) ||
                        !namesModule(owner->name)) {
                        substitute(node.receiver);
                    }
                    each(node.args);
                    each(node.namedArgs);
                    each(node.block);
                } else if constexpr (std::is_same_v<T, ast::FunctionCall>) {
                    each(node.args);
                    each(node.namedArgs);
                    each(node.block);
                } else if constexpr (std::is_same_v<T, ast::RecordConstruction>) {
                    each(node.fields);
                } else if constexpr (std::is_same_v<T, ast::BinaryOp>) {
                    substitute(node.left);
                    substitute(node.right);
                } else if constexpr (std::is_same_v<T, ast::UnaryOp>) {
                    substitute(node.operand);
                } else if constexpr (
                    std::is_same_v<T, ast::TupleExpr> || std::is_same_v<T, ast::BlockExpr> ||
                    std::is_same_v<T, ast::LoopExpr> || std::is_same_v<T, ast::SpawnExpr>) {
                    if constexpr (std::is_same_v<T, ast::TupleExpr>) {
                        each(node.elements);
                    } else {
                        body(node.body);
                    }
                } else if constexpr (std::is_same_v<T, ast::ListExpr>) {
                    each(node.elements);
                    each(node.rest);
                } else if constexpr (std::is_same_v<T, ast::MapExpr>) {
                    for (auto& entry : node.entries) {
                        substitute(entry.key);
                        substitute(entry.value);
                    }
                } else if constexpr (std::is_same_v<T, ast::RangeExpr>) {
                    substitute(node.start);
                    substitute(node.end);
                } else if constexpr (std::is_same_v<T, ast::IfExpr>) {
                    inPattern(node.letPattern);
                    substitute(node.condition);
                    std::vector<std::string> names;
                    if (node.letPattern) {
                        patternNames(*node.letPattern, names);
                    }
                    inScope(names, [&] { body(node.thenBody); });
                    for (auto& [condition, branch] : node.elifs) {
                        substitute(condition);
                        body(branch);
                    }
                    if (node.elseBody) {
                        body(*node.elseBody);
                    }
                } else if constexpr (std::is_same_v<T, ast::MatchExpr>) {
                    substitute(node.subject);
                    each(node.clauses);
                } else if constexpr (std::is_same_v<T, ast::ReceiveExpr>) {
                    each(node.clauses);
                    each(node.timeout);
                    each(node.afterBody);
                } else if constexpr (std::is_same_v<T, ast::WhileExpr>) {
                    substitute(node.condition);
                    body(node.body);
                } else if constexpr (
                    std::is_same_v<T, ast::LetExpr> || std::is_same_v<T, ast::VarExpr> ||
                    std::is_same_v<T, ast::AssignExpr> || std::is_same_v<T, ast::ReturnExpr>) {
                    if constexpr (
                        std::is_same_v<T, ast::LetExpr> || std::is_same_v<T, ast::VarExpr>) {
                        inPattern(node.pattern);
                    }
                    substitute(node.value);
                } else if constexpr (std::is_same_v<T, ast::Lambda>) {
                    std::vector<std::string> names;
                    for (const auto& param : node.params) {
                        if (param.name != "_") {
                            names.push_back(param.name);
                        }
                    }
                    inScope(names, [&] {
                        body(node.body);
                        if (node.rescue) {
                            each(*node.rescue);
                        }
                    });
                } else if constexpr (std::is_same_v<T, ast::ShorthandLambda>) {
                    substitute(node.lambda);
                } else if constexpr (std::is_same_v<T, ast::SpreadExpr>) {
                    substitute(node.inner);
                } else if constexpr (std::is_same_v<T, ast::TrailingIf>) {
                    substitute(node.expr);
                    substitute(node.condition);
                } else if constexpr (std::is_same_v<T, ast::ThenElseExpr>) {
                    substitute(node.condition);
                    substitute(node.thenExpr);
                    substitute(node.elseExpr);
                } else if constexpr (std::is_same_v<T, ast::CurryExpr>) {
                    for (auto& group : node.argGroups) {
                        each(group);
                    }
                } else if constexpr (std::is_same_v<T, ast::TryExpr>) {
                    substitute(node.operand);
                } else if constexpr (std::is_same_v<T, ast::TryingExpr>) {
                    each(node.body);
                    each(node.rescue);
                } else if constexpr (std::is_same_v<T, ast::UsingExpr>) {
                    body(node.body);
                } else if constexpr (std::is_same_v<T, ast::WithExpr>) {
                    substitute(node.value);
                    body(node.body);
                }
                // Remaining kinds hold no sub-expressions: the literals,
                // Identifier/UpperIdentifier (handled above), ThisExpr,
                // Break/Next, CurryPlaceholder, ErrorNode.
            },
            expr.kind);
    }

    // A body walkScopeBodies visits.
    auto scopeBody(ast::FunctionDef& fn) -> void {
        functionBody(fn);
    }
    auto scopeBody(std::vector<ast::ExprPtr>& expressions) -> void {
        body(expressions);
    }
    auto scopeBody(ast::ExprPtr& expression) -> void {
        substitute(expression);
    }

    auto functionBody(ast::FunctionDef& fn) -> void {
        for (auto& clause : fn.clauses) {
            for (auto& param : clause.params) {
                if (param.defaultValue) {
                    substitute(*param.defaultValue);
                }
                if (param.pattern) {
                    inPattern(*param.pattern);
                }
            }
            std::vector<std::string> names;
            for (const auto& param : clause.params) {
                if (param.name && *param.name != "_") {
                    names.push_back(*param.name);
                }
                if (param.pattern) {
                    patternNames(**param.pattern, names);
                }
            }
            inScope(names, [&] {
                body(clause.body);
                if (clause.rescue) {
                    each(*clause.rescue);
                }
            });
        }
    }
};

// Turn the driver loops in a generated `make`'s body into the functions they
// declared. The evaluator already ran them (in the scope that had this make's
// own loop variable bound) and recorded the results on `decl.nested`; this
// splices those in and drops the loops, so what reaches a backend is an
// ordinary `make` full of ordinary functions.
//
// Each nested declaration carries its OWN captured bindings — the inner loop's
// variable — which the outer make's bindings do not include, so the
// substitution has to happen here rather than being left to the caller's pass.
auto spliceTypes(
    ast::FunctionDef& function,
    const std::vector<interpreter::ValuePtr>& values,
    std::vector<semantic::Diagnostic>& diagnostics,
    bool& ok) -> void;

auto spliceNestedFunctions(
    ast::MakeDef& make,
    const interpreter::Evaluator::GeneratedDeclaration& decl,
    std::vector<semantic::Diagnostic>& diagnostics,
    bool& ok) -> void {
    decltype(make.body) kept;
    for (auto& item : make.body) {
        if (!std::holds_alternative<ast::ExprPtr>(item)) {
            kept.push_back(std::move(item));
        }
    }
    make.body = std::move(kept);

    for (const auto& nested : decl.nested) {
        const auto* fnTemplate = std::get_if<std::shared_ptr<ast::FunctionDef>>(&nested.function);
        if (!fnTemplate || !*fnTemplate) {
            // Not a missing feature: a `make` body holds functions, and
            // `make Foo do type Q = Int end` is "Unexpected token in make
            // body" in ordinary source too. Generation is held to the same
            // grammar as what you could write by hand.
            addError(diagnostics, nested.location, diag::Code::MakeBodyGeneratesNonFunction);
            ok = false;
            continue;
        }
        if (nested.name.empty()) {
            addError(diagnostics, nested.location, diag::Code::GeneratedFunctionEmptyName);
            ok = false;
            continue;
        }
        auto function = ast::clone(**fnTemplate);
        function->name = nested.name;
        function->location = nested.location;
        spliceTypes(*function, nested.typeSplices, diagnostics, ok);
        Constants captured;
        for (const auto& [bound, value] : nested.bindings) {
            captured.emplace(bound, value);
        }
        for (const auto& clause : function->clauses) {
            for (const auto& param : clause.params) {
                if (param.name) {
                    captured.erase(*param.name);
                }
            }
        }
        Substituter inner{captured, diagnostics, {}, {}, {}, {}, {}};
        inner.functionBody(*function);
        make.body.push_back(std::move(function));
    }
}

// A dotted type name (`Quantity.Length`), or nothing when `text` is not one.
auto spliceTypeName(const std::string& text) -> std::optional<ast::TypeName> {
    ast::TypeName name;
    for (std::size_t start = 0; start <= text.size();) {
        const auto end = std::min(text.find('.', start), text.size());
        const auto part = text.substr(start, end - start);
        start = end + 1;
        const bool upper = !part.empty() && part.front() >= 'A' && part.front() <= 'Z';
        const bool word = std::all_of(
            part.begin(), part.end(), [](unsigned char c) { return std::isalnum(c) || c == '_'; });
        if (!upper || !word) {
            return std::nullopt;
        }
        name.parts.push_back(part);
    }
    return name;
}

// The type a splice's value names: a type named as a value (the reflection
// record `Type`, with its arguments) or a String that spells a type name.
auto spliceTypeOf(const interpreter::ValuePtr& value, SourceLocation location) -> ast::TypeExprPtr {
    if (!value) {
        return nullptr;
    }
    std::string text;
    const interpreter::ListValue* args = nullptr;
    if (const auto* written = std::get_if<interpreter::StringValue>(&value->data)) {
        text = written->value;
    } else if (const auto* record = std::get_if<interpreter::RecordValue>(&value->data);
               record && record->typeName == kex::names::kTypeRecord) {
        const auto name = record->fields.find("name");
        const auto arguments = record->fields.find("args");
        if (name == record->fields.end() || !name->second) {
            return nullptr;
        }
        text = name->second->toString();
        if (arguments != record->fields.end() && arguments->second) {
            args = std::get_if<interpreter::ListValue>(&arguments->second->data);
        }
    } else {
        return nullptr;
    }
    auto name = spliceTypeName(text);
    if (!name) {
        return nullptr;
    }
    auto type = std::make_unique<ast::TypeExpr>();
    type->location = location;
    if (!args || args->elements.empty()) {
        type->kind = std::move(*name);
        return type;
    }
    ast::GenericType applied{std::move(*name), {}};
    for (const auto& argument : args->elements) {
        auto argumentType = spliceTypeOf(argument, location);
        if (!argumentType) {
            return nullptr;
        }
        applied.args.push_back(std::move(argumentType));
    }
    type->kind = std::move(applied);
    return type;
}

// Replaces each type splice of a generated function's signature with the
// type its value names (`-> Measure<%{dimension}>`). The evaluator recorded
// the values in the order ast::forEachSignatureTypeSplice visits them.
auto spliceTypes(
    ast::FunctionDef& function,
    const std::vector<interpreter::ValuePtr>& values,
    std::vector<semantic::Diagnostic>& diagnostics,
    bool& ok) -> void {
    std::size_t next = 0;
    ast::forEachSignatureTypeSplice(function, [&](ast::TypeExpr& type) {
        const auto value = next < values.size() ? values[next] : nullptr;
        ++next;
        auto spliced = spliceTypeOf(value, type.location);
        if (!spliced) {
            addError(
                diagnostics, type.location, diag::Code::TypeSpliceNotAType,
                {{"text", value ? value->toString() : std::string{}}});
            ok = false;
            return;
        }
        type.kind = std::move(spliced->kind);
    });
}

// Hygiene substitution over every function of a generated `make`.
//
// Each function's own parameters must WIN over a captured loop variable of the
// same name, and the map is shared across functions, so the erasures have to be
// undone between them — hence the per-function copy rather than one mutated map.
auto substituteMakeBodies(ast::MakeDef& make, Substituter& base, const Constants& captured)
    -> void {
    auto forFunction = [&](ast::FunctionDef& fn) {
        Constants shadowed = captured;
        for (const auto& clause : fn.clauses) {
            for (const auto& param : clause.params) {
                if (param.name) {
                    shadowed.erase(*param.name);
                }
            }
        }
        Substituter inner{shadowed, base.diagnostics, {}, {}, {}, {}, {}, base.reify};
        inner.functionBody(fn);
    };
    for (auto& item : make.body) {
        std::visit(
            [&](auto& node) {
                using Ptr = std::decay_t<decltype(*node)>;
                if (!node) {
                    return;
                }
                if constexpr (std::is_same_v<Ptr, ast::FunctionDef>) {
                    forFunction(*node);
                } else if constexpr (std::is_same_v<Ptr, ast::VisibilityBlock>) {
                    for (auto& inner : node->items) {
                        if (auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&inner)) {
                            if (*fn) {
                                forFunction(**fn);
                            }
                        }
                    }
                }
                // TypeAnnotation holds types, not expressions — nothing to do.
            },
            item);
    }
}

// Applies `visitor` to every function/main body reachable in `items`.
//
// `intoCompiled` false stops at a `compiled do` block. Constant substitution
// wants to go in (a constant may be used by another declaration there); chain
// collapse must not, since those bodies ARE the builder being collapsed.
template <typename Items, typename Visit>
auto walkBodies(Items& items, Visit&& visit, bool intoCompiled = true) -> void {
    for (auto& item : items) {
        std::visit(
            [&](auto& node) {
                using Ptr = std::decay_t<decltype(*node)>;
                if (!node) {
                    return;
                }
                if constexpr (std::is_same_v<Ptr, ast::FunctionDef>) {
                    visit(*node);
                } else if constexpr (std::is_same_v<Ptr, ast::MainBlock>) {
                    for (auto& expr : node->body) {
                        visit(expr);
                    }
                } else if constexpr (std::is_same_v<Ptr, ast::MakeDef>) {
                    walkBodies(node->body, visit, intoCompiled);
                } else if constexpr (std::is_same_v<Ptr, ast::ModuleDef>) {
                    walkBodies(node->body, visit, intoCompiled);
                } else if constexpr (std::is_same_v<Ptr, ast::CompiledBlock>) {
                    if (intoCompiled) {
                        walkBodies(node->items, visit, intoCompiled);
                    }
                } else if constexpr (std::is_same_v<Ptr, ast::VisibilityBlock>) {
                    walkBodies(node->items, visit, intoCompiled);
                }
            },
            item);
    }
}

// Like walkBodies, but deliberately stops at a nested module. Compile-time
// constants are lexical: a bare `X` in module A must not be substituted with
// module B's `X`, so each module gets its own Substituter invocation.
// `inMake` runs the walk of a `make` block's bodies, for a visitor to whom
// the block's own functions are names in scope there.
struct WalkMake {
    template <typename Walk>
    auto operator()(const ast::MakeDef&, Walk&& walk) const -> void {
        walk();
    }
};
template <typename Items, typename Visit, typename InMake = WalkMake>
auto walkScopeBodies(Items& items, Visit&& visit, const InMake& inMake = {}) -> void {
    for (auto& item : items) {
        std::visit(
            [&](auto& node) {
                using Ptr = std::decay_t<decltype(*node)>;
                if (!node) {
                    return;
                }
                if constexpr (std::is_same_v<Ptr, ast::FunctionDef>) {
                    visit(*node);
                } else if constexpr (std::is_same_v<Ptr, ast::MainBlock>) {
                    visit(node->body);
                } else if constexpr (std::is_same_v<Ptr, ast::MakeDef>) {
                    inMake(*node, [&] { walkScopeBodies(node->body, visit, inMake); });
                } else if constexpr (std::is_same_v<Ptr, ast::VisibilityBlock>) {
                    walkScopeBodies(node->items, visit, inMake);
                } else if constexpr (std::is_same_v<Ptr, ast::CompiledBlock>) {
                    walkScopeBodies(node->items, visit, inMake);
                }
                // ModuleDef starts a new lexical constant scope and is walked
                // by the caller with a different Substituter.
            },
            item);
    }
}

// ---------------------------------------------------------------------------
// Chain collapse
//
// A function declared inside a `compiled do` block, called as the TERMINAL of a
// chain whose every argument is already known at compile time, is evaluated
// during compilation and the result reified in place. That is what turns a
// builder like `SQL.select(:all).from(:users).emit()` from a sequence of
// record allocations into the string literal it always described.
//
// The rule is deliberately SYNTACTIC — no dataflow analysis. An expression
// qualifies when the walk can see that it is made of literals and compiled
// calls, and nothing else. Anything mentioning a runtime name (a parameter, a
// local, a global) is left to run at runtime, which is also the entire reason
// `q2`/`q3` in examples/compiled_sql.kex still build normally: free-variable
// placeholders are the next slice, not this one.
//
// Evaluation is attempted, not proven: a candidate that throws in the sandbox
// simply keeps its runtime form. Compiled-block code is required to be pure,
// so a failed attempt leaves nothing behind.
// ---------------------------------------------------------------------------

// Names declared inside a `compiled do` block that a use site can call: the
// block's own functions plus the functions of any `make` it holds. A chain is a
// candidate only if its outermost call names one of these, so ordinary runtime
// code is never evaluated at compile time.
struct CompiledNames {
    // Free/top-level compiled functions.
    std::unordered_set<std::string> functions;
    // Functions declared directly in a module's compiled block (`Css::px`).
    std::unordered_set<std::string> qualified;
    // Receiver functions declared by a make inside a compiled block. Their
    // owner is determined by the runtime receiver, not a namespace qualifier.
    std::unordered_set<std::string> makeFunctions;

    auto empty() const -> bool {
        return functions.empty() && qualified.empty() && makeFunctions.empty();
    }
};

auto collectMakeFunctions(const ast::MakeDef& make, CompiledNames& into) -> void {
    auto collect = [&](auto&& self, const auto& items) -> void {
        for (const auto& entry : items) {
            std::visit(
                [&](const auto& node) {
                    using Ptr = std::decay_t<decltype(*node)>;
                    if (!node) {
                        return;
                    }
                    if constexpr (std::is_same_v<Ptr, ast::FunctionDef>) {
                        into.makeFunctions.insert(node->name);
                    } else if constexpr (std::is_same_v<Ptr, ast::VisibilityBlock>) {
                        self(self, node->items);
                    }
                },
                entry);
        }
    };
    collect(collect, make.body);
}

auto collectDeclaredNames(
    const std::vector<ast::CompiledItem>& items, const std::string& scope, CompiledNames& into)
    -> void {
    for (const auto& entry : items) {
        if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&entry)) {
            if (!*fn || ast::isValueBinding(**fn)) {
                continue;
            }
            if (scope.empty()) {
                into.functions.insert((*fn)->name);
            } else {
                into.qualified.insert(qualifiedName(scope, (*fn)->name));
            }
        } else if (const auto* make = std::get_if<std::unique_ptr<ast::MakeDef>>(&entry)) {
            if (*make) {
                collectMakeFunctions(**make, into);
            }
        }
    }
}

// Every `compiled do` block in the program, at top level or inside a module.
auto compiledNames(const ast::Program& program) -> CompiledNames {
    CompiledNames names;
    auto scan = [&](auto&& self, const auto& items, const std::string& scope) -> void {
        for (const auto& item : items) {
            if (const auto* block = std::get_if<std::unique_ptr<ast::CompiledBlock>>(&item)) {
                if (*block) {
                    collectDeclaredNames((*block)->items, scope, names);
                }
            } else if (const auto* mod = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item)) {
                if (*mod) {
                    self(self, (*mod)->body, (*mod)->name);
                }
            }
        }
    };
    scan(scan, program.items, std::string{});
    return names;
}

// The text of a string the compiler already knows, or nullopt.
//
// An ordinary `"..."` literal is ALWAYS parsed with interpolating = true and
// its text split into `parts`/`values` (parser.cxx), even when it holds no
// `${...}` at all — interpolating only means "this token could have held
// one", not "it does". So the question is whether every interpolated VALUE is
// itself known: none at all for a plain `"data.txt"`, or only literals, which
// is what `"views/${name}.ket"` becomes once a compile-time `name` (a
// `compiled do` loop variable, or a dispatch parameter) is substituted.
//
// The parser writes each hole as `value.showValue` (parser.cxx's
// kShowFunction); a String shows as its own text, so that call is looked
// through.
auto holeValue(const ast::Expr& hole) -> const ast::Expr* {
    const auto* call = std::get_if<ast::DotCall>(&hole.kind);
    if (call && call->name == "showValue" && call->receiver && call->args.empty() &&
        call->namedArgs.empty() && !call->block) {
        return call->receiver.get();
    }
    return &hole;
}

auto knownText(const ast::Expr& expr) -> std::optional<std::string> {
    const auto* literal = std::get_if<ast::StringLiteral>(&expr.kind);
    if (!literal) {
        return std::nullopt;
    }
    if (!literal->interpolating) {
        return literal->value;
    }
    if (literal->values.empty()) {
        return literal->parts.empty() ? std::string{} : literal->parts.front();
    }
    std::string text;
    for (std::size_t i = 0; i < literal->parts.size(); i++) {
        text += literal->parts[i];
        if (i >= literal->values.size()) {
            continue;
        }
        if (!literal->values[i]) {
            return std::nullopt;
        }
        auto hole = knownText(*holeValue(*literal->values[i]));
        if (!hole) {
            return std::nullopt;
        }
        text += *hole;
    }
    return text;
}

// Folds `Kex.embed("path")` into the literal text of that file, read at
// compile time (kexhq/kex#171 M2). Unlike chain collapse below, this needs
// no sandbox run: there is nothing to evaluate, only a syntactic shape to
// recognize and a file to read, so `claim` does the whole job in place.
//
// The argument must be a PLAIN string literal — not interpolated, not a
// runtime expression — because the path has to be knowable to the compiler.
// `Template.embed("build/${target}.ket")` cannot mean anything at compile
// time no matter how eagerly this walk runs.
struct EmbedFolder {
    // The directory `Kex.embed`'s relative paths resolve against: the
    // enclosing source file's own directory, exactly like `#include` or
    // Rust's `include_str!` — never the process's current directory, which
    // would make the same program embed a different file depending on where
    // it happened to be invoked from.
    std::filesystem::path sourceDir;
    bool mayEmbed;
    std::vector<semantic::Diagnostic>& diagnostics;
    bool ok = true;

    static auto isKexReceiver(const ast::Expr& expr) -> bool {
        const auto* upper = std::get_if<ast::UpperIdentifier>(&expr.kind);
        return upper && upper->name == names::kRuntimeRoot;
    }

    auto fail(const SourceLocation& location, diag::Code code, diag::Args args = {}) -> bool {
        addError(diagnostics, location, code, std::move(args));
        ok = false;
        return true; // claimed: still stop the walk here either way.
    }

    auto claim(ast::ExprPtr& slot) -> bool {
        if (!slot) {
            return false;
        }
        const auto* call = std::get_if<ast::DotCall>(&slot->kind);
        if (!call || call->name != names::kEmbedFunction || !call->receiver ||
            !isKexReceiver(*call->receiver)) {
            return false;
        }
        if (!mayEmbed) {
            return fail(slot->location, diag::Code::EmbedInSandbox);
        }
        if (call->args.size() != 1 || !call->namedArgs.empty() || call->block) {
            return fail(slot->location, diag::Code::EmbedArity);
        }
        if (!std::holds_alternative<ast::StringLiteral>(call->args[0]->kind)) {
            return fail(slot->location, diag::Code::EmbedArgumentNotLiteral);
        }
        auto path = knownText(*call->args[0]);
        if (!path) {
            return fail(slot->location, diag::Code::EmbedArgumentInterpolated);
        }
        std::filesystem::path target = sourceDir / *path;
        noteDependency(target.string());
        std::ifstream file(target, std::ios::binary);
        if (!file) {
            return fail(slot->location, diag::Code::EmbedCannotRead, {{"path", target.string()}});
        }
        std::ostringstream contents;
        contents << file.rdbuf();
        slot->kind = ast::StringLiteral{contents.str(), false};
        return true;
    }
};

// Runs EmbedFolder over the whole program — every function, `make` function
// and `main` body, inside a `compiled do` block or not. Deliberately NOT
// gated behind whether the program has any `compiled` block at all: embed
// folding is unconditional, unlike everything below it in this file.
auto foldEmbeds(
    ast::Program& program,
    const ExpandOptions& options,
    std::vector<semantic::Diagnostic>& diagnostics) -> bool {
    EmbedFolder folder{
        std::filesystem::path(options.sourcePath).parent_path(), options.mayEmbed, diagnostics};
    Constants none;
    Substituter walk{none, diagnostics, {}, {}, {}};
    walk.onSlot = [&](ast::ExprPtr& slot) { return folder.claim(slot); };
    walkBodies(program.items, [&](auto& target) {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, ast::FunctionDef>) {
            walk.functionBody(target);
        } else {
            walk.substitute(target);
        }
    });
    return folder.ok;
}

// ---------------------------------------------------------------------------
// Embed dispatch (kexhq/kex#544)
//
// `Kex.embed` needs a path the compiler knows, which on its own makes a
// `render(name)` impossible to write: the name is a parameter. But when every
// hole in the path names a String parameter of the enclosing function, the
// files it can mean are knowable — they are the ones on disk that fit the
// pattern. So the clause becomes one clause per matching file, each with
// those parameters fixed to a literal pattern and the literal substituted
// into its body:
//
//   let render(name: String, who: String) -> String =
//     Template.text(Kex.embed("views/${name}.ket"))(who)
//
// is, given views/bye.ket and views/hello.ket,
//
//   let render("bye", who: String) -> String = Template.text(Kex.embed("views/bye.ket"))(who)
//   let render("hello", who: String) -> String = Template.text(Kex.embed("views/hello.ket"))(who)
//
// which the ordinary folds below finish. The function stays an ordinary
// function: callable from other modules, and with a name chosen at run time.
// A name no file has matches no clause. A hole matches one path segment, so
// `views/${name}.ket` never reaches into views/admin/.
// ---------------------------------------------------------------------------

struct EmbedPattern {
    SourceLocation location;
    std::vector<std::string> parts; // literal text around the holes
    std::vector<std::string> holes; // the parameter each hole names
};

// The first `Kex.embed` in `clause` whose holes all name one of `params`.
auto findDispatchEmbed(
    ast::FunctionClause& clause,
    const std::unordered_set<std::string>& params,
    std::vector<semantic::Diagnostic>& diagnostics) -> std::optional<EmbedPattern> {
    std::optional<EmbedPattern> found;
    Constants none;
    Substituter walk{none, diagnostics, {}, {}, {}};
    bool splitting = false;
    walk.alsoSplit = [&](const std::string&) { return splitting; };
    walk.onSlot = [&](ast::ExprPtr& slot) {
        if (found || !slot) {
            return found.has_value();
        }
        auto* call = std::get_if<ast::DotCall>(&slot->kind);
        if (!call || call->name != names::kEmbedFunction || !call->receiver ||
            !EmbedFolder::isKexReceiver(*call->receiver) || call->args.size() != 1 ||
            !call->args[0]) {
            return false;
        }
        auto* literal = std::get_if<ast::StringLiteral>(&call->args[0]->kind);
        if (!literal) {
            return true;
        }
        splitting = true;
        walk.walkChildren(*call->args[0]);
        splitting = false;
        if (literal->values.empty()) {
            return true;
        }
        EmbedPattern pattern{slot->location, literal->parts, {}};
        for (const auto& value : literal->values) {
            const auto* name =
                value ? std::get_if<ast::Identifier>(&holeValue(*value)->kind) : nullptr;
            if (!name || !params.count(name->name)) {
                return true;
            }
            pattern.holes.push_back(name->name);
        }
        if (pattern.parts.size() != pattern.holes.size() + 1) {
            return true;
        }
        found = std::move(pattern);
        return true;
    };
    for (auto& param : clause.params) {
        if (param.defaultValue) {
            walk.substitute(*param.defaultValue);
        }
    }
    walk.body(clause.body);
    if (clause.rescue) {
        walk.each(*clause.rescue);
    }
    return found;
}

// Every file under `sourceDir` that fits `pattern`, sorted, as the text each
// hole matched.
auto matchEmbedPattern(const EmbedPattern& pattern, const std::filesystem::path& sourceDir)
    -> std::vector<std::vector<std::string>> {
    auto escape = [](const std::string& text) {
        std::string out;
        for (char c : text) {
            if (std::strchr("\\^$.|?*+()[]{}", c)) {
                out += '\\';
            }
            out += c;
        }
        return out;
    };
    // A parameter named twice must match the same text both times.
    std::unordered_map<std::string, std::size_t> group;
    std::string expression = escape(pattern.parts[0]);
    for (std::size_t i = 0; i < pattern.holes.size(); i++) {
        auto seen = group.find(pattern.holes[i]);
        if (seen != group.end()) {
            expression += "\\" + std::to_string(seen->second);
        } else {
            group.emplace(pattern.holes[i], group.size() + 1);
            expression += "([^/]+)";
        }
        expression += escape(pattern.parts[i + 1]);
    }
    const std::regex matcher(expression);

    const auto& lead = pattern.parts[0];
    const auto slash = lead.rfind('/');
    const bool absolute = !lead.empty() && lead.front() == '/';
    const auto root =
        slash == std::string::npos ? sourceDir : sourceDir / lead.substr(0, slash + 1);
    std::vector<std::vector<std::string>> matches;
    std::error_code error;
    // The directories, not only the files that matched: one more file
    // there is one more clause, and adding it changes its directory.
    noteDependency(root.string());
    if (!std::filesystem::is_directory(root, error)) {
        return matches;
    }
    std::filesystem::recursive_directory_iterator walk(root, error), end;
    for (; !error && walk != end; walk.increment(error)) {
        if (walk->is_directory(error)) {
            noteDependency(walk->path().string());
        }
        if (!walk->is_regular_file(error)) {
            continue;
        }
        const auto candidate = absolute
                                   ? walk->path().generic_string()
                                   : walk->path().lexically_relative(sourceDir).generic_string();
        std::smatch match;
        if (!std::regex_match(candidate, match, matcher)) {
            continue;
        }
        std::vector<std::string> captured;
        for (const auto& hole : pattern.holes) {
            captured.push_back(match[group.at(hole)].str());
        }
        matches.push_back(std::move(captured));
    }
    std::sort(matches.begin(), matches.end());
    return matches;
}

auto expandEmbedDispatch(
    ast::Program& program,
    const std::string& sourcePath,
    std::vector<semantic::Diagnostic>& diagnostics) -> bool {
    const auto sourceDir = std::filesystem::path(sourcePath).parent_path();
    bool ok = true;
    auto dispatch = [&](ast::FunctionDef& fn) {
        // Most functions embed nothing; leave their clauses where they are.
        if (!std::any_of(fn.clauses.begin(), fn.clauses.end(), [&](ast::FunctionClause& clause) {
                std::unordered_set<std::string> params;
                for (const auto& param : clause.params) {
                    if (param.name && !param.pattern && !param.defaultValue) {
                        params.insert(*param.name);
                    }
                }
                return findDispatchEmbed(clause, params, diagnostics).has_value();
            })) {
            return;
        }
        std::vector<ast::FunctionClause> clauses;
        for (auto& clause : fn.clauses) {
            std::unordered_set<std::string> params;
            for (const auto& param : clause.params) {
                if (param.name && !param.pattern && !param.defaultValue) {
                    params.insert(*param.name);
                }
            }
            auto pattern = findDispatchEmbed(clause, params, diagnostics);
            if (!pattern) {
                clauses.push_back(std::move(clause));
                continue;
            }
            auto matches = matchEmbedPattern(*pattern, sourceDir);
            if (matches.empty()) {
                std::string shown = pattern->parts[0];
                for (std::size_t i = 0; i < pattern->holes.size(); i++) {
                    shown += "${" + pattern->holes[i] + "}" + pattern->parts[i + 1];
                }
                addError(
                    diagnostics, pattern->location, diag::Code::EmbedPatternMatchesNoFile,
                    {{"pattern", shown}, {"function", fn.name}});
                ok = false;
                clauses.push_back(std::move(clause));
                continue;
            }
            for (const auto& captured : matches) {
                auto copy = ast::clone(clause);
                Constants fixed;
                for (std::size_t i = 0; i < pattern->holes.size(); i++) {
                    fixed.emplace(pattern->holes[i], interpreter::Value::string(captured[i]));
                }
                std::vector<std::string> others;
                for (auto& param : copy.params) {
                    if (!param.name || !fixed.count(*param.name)) {
                        if (param.name) {
                            others.push_back(*param.name);
                        }
                        continue;
                    }
                    auto literal = std::make_unique<ast::Pattern>();
                    literal->location = pattern->location;
                    literal->kind = ast::LiteralPattern{Token{
                        TokenType::RawString,
                        captured
                            [std::find(pattern->holes.begin(), pattern->holes.end(), *param.name) -
                             pattern->holes.begin()],
                        pattern->location}};
                    param.pattern = std::move(literal);
                    param.name.reset();
                    param.type.reset();
                }
                Substituter fill{fixed, diagnostics, {}, {}, {}};
                for (auto& param : copy.params) {
                    if (param.defaultValue) {
                        fill.substitute(*param.defaultValue);
                    }
                }
                fill.inScope(others, [&] {
                    fill.body(copy.body);
                    if (copy.rescue) {
                        fill.each(*copy.rescue);
                    }
                });
                clauses.push_back(std::move(copy));
            }
        }
        fn.clauses = std::move(clauses);
    };
    walkBodies(
        program.items,
        [&](auto& target) {
            using T = std::decay_t<decltype(target)>;
            if constexpr (std::is_same_v<T, ast::FunctionDef>) {
                dispatch(target);
            }
        },
        /*intoCompiled=*/false);
    return ok;
}

// ---------------------------------------------------------------------------
// Template lowering (kexhq/kex#171 M3): `Template.text(source)` /
// `Template.html(source)`, given a compile-time-known SOURCE STRING (almost
// always `Kex.embed(...)`, already folded to a literal by foldEmbeds above),
// become a brand-new top-level function — the holes compiled into real,
// type-checked Kex, exactly as the design insists on ("the mechanism is
// compilation, not interpretation"). The call site is replaced with `~name`,
// a reference to that function.
//
// CALL IT POSITIONALLY, not with named arguments, until kexhq/kex#309 is
// fixed: `readme(name: ..., library: ..., ...)`, the calling convention the
// design doc itself sketches, is NOT SAFE to use on a function reached
// through `~name` right now — named-argument resolution through a curried
// reference falls back to matching by the call site's WRITTEN ORDER instead
// of by name, silently on the tree-walker and loudly (a lowering error) on
// BEAM. Positional calls (`readme(name, library, ...)`, in the parameter
// order below) are unaffected on both backends and are what every spec here
// uses. #309 was filed and diagnosed while building this.
//

// The SCANNING half is not reimplemented here: M1's `Template.scan` (already
// shipped, kexhq/kex#252) is the one source of truth for ERB syntax. This
// runs it for real, through the same sandboxed Evaluator `compiled do`
// blocks use, and reads the result straight out of the returned Value. Only
// the STRUCTURE Template.scan deliberately leaves opaque — control regions,
// nested `if`/`do |x| ... end` — is reconstructed here, and even that is
// built as real AST via the real Parser on each opaque Control node's own
// text, never by re-serializing a whole template back to source and
// re-lexing it (which would need to re-escape every Text run for no reason —
// building the AST directly needs no escaping at all).
//
// Supported control regions: `if`/`elif`/`else`, `let`/`var`, and any
// block-taking call (`<%= expr do |params| %> ... <% end %>` — most
// commonly `.map`/`.mapIndexed`/`.into`), nested to any depth. Anything
// else (`match`, `loop`, `while`, `receive`, `spawn`, `with`, `trying`) is
// not specially recognized, and — because every one of those ALSO ends its
// opening line in `do` — falls into the block-taking-call path, which wraps
// it in `.join("")`. The real type checker then reports whatever error that
// produces (`.join` on a process handle, say). Not a polished message, but a
// safe, loud failure rather than a silently wrong template, and it needs no
// rejection list kept in sync with the grammar.
//
// Free variables become the generated function's (unannotated) parameters,
// found by a syntactic scan of the lowered body — every bare Identifier not
// bound by an enclosing let/var/block-param within the template itself. This
// does not attempt to exclude a bare reference to a prelude or module-scope
// name the way a fully resolution-aware pass would (kexhq/kex#171's own
// design doc flags exactly this nuance) — expand() runs before semantic
// analysis, so no name resolution exists yet to lean on. A template whose
// hole bare-references an unqualified top-level function by name, with no
// arguments, will incorrectly treat it as a required parameter; qualified
// (`Mod.fn`) and UFCS (`x.fn`) references are unaffected, since neither
// parses as a bare Identifier. A `params: [...]` frontmatter key (already
// implemented by `Template.scan`/`Parsed#parameters`) overrides inference
// when present, fixing the name list, its order, AND — parsed the same way
// an ordinary parameter's own `: Type` is — the type each name carries.
// ---------------------------------------------------------------------------

// One node of a scanned template, read directly out of the Value
// Template.scan returned.
struct TemplateNode {
    enum class Kind { Text, Interpolate, InterpolateRaw, Control, Comment };
    Kind kind;
    std::string text;
};

// One `params: [...]` frontmatter entry: `name` alone, or `name: Type`.
// `type` is raw text, same as `Template.kex`'s own `TemplateParam` — `""`
// for a bare name, parsed into a real type only once a Param is built from
// it (lowerTemplateFunction), the same stage that would report an error in
// it.
struct ExplicitParam {
    std::string name;
    std::string type;
};

auto templateNodeKind(const std::string& tag) -> std::optional<TemplateNode::Kind> {
    if (tag == "Text") {
        return TemplateNode::Kind::Text;
    }
    if (tag == "Interpolate") {
        return TemplateNode::Kind::Interpolate;
    }
    if (tag == "InterpolateRaw") {
        return TemplateNode::Kind::InterpolateRaw;
    }
    if (tag == "Control") {
        return TemplateNode::Kind::Control;
    }
    if (tag == "Comment") {
        return TemplateNode::Kind::Comment;
    }
    return std::nullopt;
}

// `Parser::error` records its message in `parser.diagnostics()` and then
// THROWS (parser.cxx: `m_diagnostics.push_back(...); throw ParseError{...};`)
// — fine for parseProgram's own top-level recovery loop, not for a bare
// `parseExpr()`/`parseTypeExpr()` call on a standalone fragment, which has
// no such loop above it. Parsing a template hole, control region, or
// `params:` type this way is exactly that: without this, a genuinely
// unparseable fragment (`<%= ->->-> %>`) crashed the whole compiler with an
// uncaught exception ("Internal error: ...") instead of the intended
// diagnostic — the exception is swallowed here so the caller's existing
// `!result || !parser.diagnostics().empty()` check (already written for the
// ordinary "parsed but empty" failure) also catches this one.
template <typename Parse>
auto parseOrDiagnose(Parse&& parse) -> decltype(parse()) {
    try {
        return parse();
    } catch (const std::exception&) {
        return nullptr;
    }
}

using kex::trimmed;

// The options of the `expand` call in progress: what a template scan reads
// its cache settings from, without threading them through every folder and
// lowerer between `expand` and the scan. One compile is one thread.
thread_local const ExpandOptions* activeOptions = nullptr;

// One scanned template, as the cache keeps it.
struct ScannedTemplate {
    std::vector<TemplateNode> nodes;
    std::vector<ExplicitParam> explicitParams;
};

auto scanCacheKey(const std::string& source, const std::string& toolchainKey) -> std::string {
    const std::string material = "kex-template-scan-v1\n" + toolchainKey + "\n" + source;
    return sha256Hex(material);
}

auto scanCachePath(const std::filesystem::path& root, const std::string& key)
    -> std::filesystem::path {
    return root / "templates" / key.substr(0, 2) / (key + ".scan");
}

// Every string written as its length, a newline, then its bytes: a
// template's text may hold anything, newlines included.
auto writeCachedString(std::ostream& out, const std::string& text) -> void {
    out << text.size() << "\n" << text;
}

// A length longer than the rest of the file is a garbled entry, refused
// before anything is allocated for it.
auto readCachedString(std::istream& in, std::uintmax_t fileSize, std::string& text) -> bool {
    std::size_t size = 0;
    if (!(in >> size)) {
        return false;
    }
    if (in.get() != '\n') {
        return false;
    }
    const auto at = in.tellg();
    if (at < 0 || size > fileSize - static_cast<std::uintmax_t>(at)) {
        return false;
    }
    text.assign(size, '\0');
    return static_cast<bool>(in.read(text.data(), static_cast<std::streamsize>(size)));
}

// A cached scan, or nullopt when there is no complete entry: the first line
// marks a finished write, and a short or garbled file reads as no entry.
auto readScanCache(const std::filesystem::path& entry) -> std::optional<ScannedTemplate> {
    std::error_code ec;
    const auto fileSize = std::filesystem::file_size(entry, ec);
    if (ec) {
        return std::nullopt;
    }
    std::ifstream in(entry, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::string header;
    if (!std::getline(in, header) || header != "kex-template-scan") {
        return std::nullopt;
    }
    ScannedTemplate scanned;
    std::size_t nodeCount = 0;
    if (!(in >> nodeCount)) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < nodeCount; i++) {
        int kind = 0;
        if (!(in >> kind) || kind < 0 || kind > static_cast<int>(TemplateNode::Kind::Comment)) {
            return std::nullopt;
        }
        std::string text;
        if (!readCachedString(in, fileSize, text)) {
            return std::nullopt;
        }
        scanned.nodes.push_back({static_cast<TemplateNode::Kind>(kind), std::move(text)});
    }
    std::size_t paramCount = 0;
    if (!(in >> paramCount)) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < paramCount; i++) {
        ExplicitParam param;
        if (!readCachedString(in, fileSize, param.name) ||
            !readCachedString(in, fileSize, param.type)) {
            return std::nullopt;
        }
        scanned.explicitParams.push_back(std::move(param));
    }
    return scanned;
}

// Written beside the final name and renamed into place, so two builds
// sharing the cache never read half an entry; a failed write only means the
// next build scans that template again.
auto writeScanCache(const std::filesystem::path& entry, const ScannedTemplate& scanned) -> void {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(entry.parent_path(), ec);
    if (ec) {
        return;
    }
    // A suffix no other writer of the same entry picks: a random value for
    // this process, and a count within it.
    static const auto process = [] {
        std::random_device device;
        return (static_cast<unsigned long long>(device()) << 32) ^ device();
    }();
    static unsigned long long counter = 0;
    auto staging = entry;
    staging += ".tmp." + std::to_string(process) + "." + std::to_string(++counter);
    {
        std::ofstream out(staging, std::ios::binary);
        if (!out) {
            return;
        }
        out << "kex-template-scan\n" << scanned.nodes.size();
        for (const auto& node : scanned.nodes) {
            out << " " << static_cast<int>(node.kind) << " ";
            writeCachedString(out, node.text);
        }
        out << " " << scanned.explicitParams.size();
        for (const auto& param : scanned.explicitParams) {
            out << " ";
            writeCachedString(out, param.name);
            out << " ";
            writeCachedString(out, param.type);
        }
        if (!out) {
            out.close();
            fs::remove(staging, ec);
            return;
        }
    }
    fs::rename(staging, entry, ec);
    if (ec) {
        fs::remove(staging, ec);
    }
}

auto scanTemplateSourceUncached(
    const std::string& source,
    std::chrono::milliseconds timeout,
    std::vector<TemplateNode>& nodes,
    std::vector<ExplicitParam>& explicitParams,
    ScanFailure& error) -> bool;

// A template's scan: this process's own, then the cache's, then a real one
// (written back to both). Only a scan that succeeded is kept — a failing one
// must report its error again on the next build.
auto scanTemplateSource(
    const std::string& source,
    std::chrono::milliseconds timeout,
    std::vector<TemplateNode>& nodes,
    std::vector<ExplicitParam>& explicitParams,
    ScanFailure& error) -> bool {
    static std::unordered_map<std::string, ScannedTemplate> scannedHere;
    // An expansion without settings of its own uses the process's
    // (setDefaultScanCache): a module the semantic pass or a sandbox expands
    // builds its own options, and scanned every template it embeds again on
    // every build — in the tree-walker, a second or more each, 45 of the
    // 50 s Slick's `app/views/chat.kex` spent in its sandboxes.
    const auto& defaults = defaultScanCache();
    const bool own = activeOptions && !activeOptions->scanCache.empty();
    const auto& cacheRoot = own ? activeOptions->scanCache : defaults.scanCache;
    const std::string& toolchainKey = own ? activeOptions->toolchainKey : defaults.toolchainKey;
    const auto key = scanCacheKey(source, toolchainKey);
    const auto use = [&](const ScannedTemplate& scanned) {
        nodes = scanned.nodes;
        explicitParams = scanned.explicitParams;
        return true;
    };
    if (auto found = scannedHere.find(key); found != scannedHere.end()) {
        return use(found->second);
    }
    const bool persistent = !cacheRoot.empty() && !toolchainKey.empty();
    const auto entry = persistent ? scanCachePath(cacheRoot, key) : std::filesystem::path{};
    if (persistent) {
        if (auto cached = readScanCache(entry)) {
            auto& kept = scannedHere.emplace(key, std::move(*cached)).first->second;
            return use(kept);
        }
    }
    ScannedTemplate scanned;
    if (!scanTemplateSourceUncached(
            source, timeout, scanned.nodes, scanned.explicitParams, error)) {
        return false;
    }
    if (persistent) {
        writeScanCache(entry, scanned);
    }
    auto& kept = scannedHere.emplace(key, std::move(scanned)).first->second;
    return use(kept);
}

// Runs the REAL `Template.scan` at compile time (via the same sandboxed
// Evaluator `compiled do` blocks use) and reads its `nodes` and frontmatter
// `params` directly out of the returned Value — no scanning logic duplicated
// here. `Template.scan` resolves fully qualified with no `using Template`
// needed, so this asks for it directly against an otherwise empty program.
//
// Returns false and sets `error` on a scan failure or a sandbox crash; both
// are compile errors at the call site, never a silently empty template.
auto scanTemplateSourceUncached(
    const std::string& source,
    std::chrono::milliseconds timeout,
    std::vector<TemplateNode>& nodes,
    std::vector<ExplicitParam>& explicitParams,
    ScanFailure& error) -> bool {
    ast::Expr sourceLit;
    sourceLit.kind = ast::StringLiteral{source, false};
    ast::Expr receiver;
    receiver.kind = ast::UpperIdentifier{"Template"};
    ast::Expr callExpr;
    {
        ast::DotCall call;
        call.receiver = std::make_unique<ast::Expr>(std::move(receiver));
        call.name = "scan";
        call.args.push_back(std::make_unique<ast::Expr>(std::move(sourceLit)));
        call.parenthesized = true;
        callExpr.kind = std::move(call);
    }

    ast::Program empty;
    std::vector<interpreter::ValuePtr> results;
    std::vector<std::string> reasons;
    try {
        SandboxClock clock;
        interpreter::Evaluator evaluator(activeOptions ? activeOptions->interfaces : nullptr);
        evaluator.loadPrelude();
        clock.started();
        interpreter::Evaluator::ExpressionRequest request{&callExpr, {}};
        results = evaluator.evaluateExpressions(empty, {request}, timeout, &reasons);
    } catch (const interpreter::EvaluationTimeout&) {
        error = {diag::Code::TemplateScanTimedOut, {{"ms", std::to_string(timeout.count())}}};
        return false;
    } catch (const std::exception& crash) {
        error = {diag::Code::CompileTimeEvaluationFailed, {{"error", crash.what()}}};
        return false;
    }
    if (results.empty() || !results[0]) {
        error = (reasons.empty() || reasons[0].empty())
                    ? ScanFailure{diag::Code::TemplateScanNotEvaluated, {}}
                    : ScanFailure{diag::Code::TemplateScanEvaluationError, {{"error", reasons[0]}}};
        return false;
    }
    auto* outcome = std::get_if<interpreter::VariantValue>(&results[0]->data);
    if (!outcome) {
        error = {diag::Code::TemplateScanNotResult, {}};
        return false;
    }
    if (outcome->tag != "Ok") {
        error =
            (outcome->args.empty() || !outcome->args[0])
                ? ScanFailure{diag::Code::TemplateScanFailed, {}}
                : ScanFailure{
                      diag::Code::TemplateDoesNotScan, {{"message", outcome->args[0]->inspect()}}};
        return false;
    }
    if (outcome->args.empty() || !outcome->args[0]) {
        error = {diag::Code::TemplateScanUnexpectedOk, {}};
        return false;
    }
    auto* parsed = std::get_if<interpreter::RecordValue>(&outcome->args[0]->data);
    if (!parsed) {
        error = {diag::Code::TemplateScanOkNotParsed, {}};
        return false;
    }

    auto nodesField = parsed->fields.find("nodes");
    if (nodesField == parsed->fields.end() || !nodesField->second) {
        error = {diag::Code::ParsedHasNoNodes, {}};
        return false;
    }
    auto* list = std::get_if<interpreter::ListValue>(&nodesField->second->data);
    if (!list) {
        error = {diag::Code::ParsedNodesNotList, {}};
        return false;
    }
    for (const auto& elem : list->elements) {
        if (!elem) {
            continue;
        }
        auto* variant = std::get_if<interpreter::VariantValue>(&elem->data);
        if (!variant || variant->args.size() != 1 || !variant->args[0]) {
            error = {diag::Code::ParsedNodesNotNode, {}};
            return false;
        }
        auto kind = templateNodeKind(variant->tag);
        if (!kind) {
            error = {diag::Code::UnknownTemplateNode, {{"tag", variant->tag}}};
            return false;
        }
        auto* text = std::get_if<interpreter::StringValue>(&variant->args[0]->data);
        if (!text) {
            error = {diag::Code::TemplateNodePayloadNotString, {}};
            return false;
        }
        nodes.push_back({*kind, text->value});
    }

    // Explicit `params: [...]` frontmatter, split the same way
    // `Parsed#parameters` does: each entry on its first `:` into a name and
    // an optional type.
    auto frontField = parsed->fields.find("frontmatter");
    if (frontField != parsed->fields.end() && frontField->second) {
        if (auto* map = std::get_if<interpreter::MapValue>(&frontField->second->data)) {
            for (const auto& [key, value] : map->entries) {
                const auto* keyStr =
                    key ? std::get_if<interpreter::StringValue>(&key->data) : nullptr;
                if (!keyStr || keyStr->value != "params" || !value) {
                    continue;
                }
                const auto* tag = std::get_if<interpreter::VariantValue>(&value->data);
                if (!tag || tag->tag != "Tags" || tag->args.empty() || !tag->args[0]) {
                    continue;
                }
                const auto* entries = std::get_if<interpreter::ListValue>(&tag->args[0]->data);
                if (!entries) {
                    continue;
                }
                for (const auto& entry : entries->elements) {
                    const auto* entryStr =
                        entry ? std::get_if<interpreter::StringValue>(&entry->data) : nullptr;
                    if (!entryStr) {
                        continue;
                    }
                    const auto colon = entryStr->value.find(':');
                    auto name = trimmed(
                        colon == std::string::npos ? entryStr->value
                                                   : entryStr->value.substr(0, colon));
                    auto type = colon == std::string::npos
                                    ? std::string{}
                                    : trimmed(entryStr->value.substr(colon + 1));
                    if (!name.empty()) {
                        explicitParams.push_back({name, type});
                    }
                }
            }
        }
    }
    return true;
}

// What one Control node's own text turns out to be, decided from its OWN
// tokens alone (never from what comes before or after it in the node list —
// that is `Lowerer::lowerScope`'s job).
enum class ControlKind { End, Else, Elif, If, LetVar, BlockOpener, Plain };

struct ControlShape {
    ControlKind kind = ControlKind::Plain;
    std::vector<Token> tokens; // this node's own tokens, EOF excluded
    Token eof{TokenType::Eof, "", SourceLocation{}, -1, -1};
    std::size_t keywordEnd = 0;           // If/Elif: condition tokens start here
    std::size_t blockOpenAt = 0;          // BlockOpener: index of the `do` token
    std::vector<std::string> blockParams; // BlockOpener: `|params|`, if any
};

auto classifyControl(const std::string& text) -> ControlShape {
    ControlShape shape;
    Lexer lexer(text, "<template>");
    for (auto& tok : lexer.tokenizeAll()) {
        if (tok.type == TokenType::Eof) {
            shape.eof = tok;
            break;
        }
        shape.tokens.push_back(std::move(tok));
    }
    if (shape.tokens.empty()) {
        return shape; // Plain, and lowerScope skips it
    }

    const auto& first = shape.tokens.front();
    if (shape.tokens.size() == 1 && first.type == TokenType::End) {
        shape.kind = ControlKind::End;
        return shape;
    }
    if (first.type == TokenType::Else) {
        shape.kind = ControlKind::Else;
        return shape;
    }
    if (first.type == TokenType::Elif) {
        shape.kind = ControlKind::Elif;
        shape.keywordEnd = 1;
        return shape;
    }
    if (first.type == TokenType::If) {
        shape.kind = ControlKind::If;
        shape.keywordEnd = 1;
        return shape;
    }
    if (first.type == TokenType::Let || first.type == TokenType::Var) {
        shape.kind = ControlKind::LetVar;
        return shape;
    }

    // A block opener: the token stream ends in `do`, or `do` followed by a
    // `|param, param|` list and nothing else.
    std::size_t doIdx = shape.tokens.size();
    for (std::size_t i = shape.tokens.size(); i-- > 0;) {
        if (shape.tokens[i].type == TokenType::Do) {
            doIdx = i;
            break;
        }
        if (shape.tokens[i].type != TokenType::Pipe &&
            shape.tokens[i].type != TokenType::LowerIdent &&
            shape.tokens[i].type != TokenType::Underscore &&
            shape.tokens[i].type != TokenType::Comma) {
            break;
        }
    }
    if (doIdx < shape.tokens.size()) {
        shape.kind = ControlKind::BlockOpener;
        shape.blockOpenAt = doIdx;
        if (doIdx + 1 < shape.tokens.size() && shape.tokens[doIdx + 1].type == TokenType::Pipe) {
            std::size_t j = doIdx + 2;
            while (j < shape.tokens.size() && shape.tokens[j].type != TokenType::Pipe) {
                if (shape.tokens[j].type == TokenType::LowerIdent) {
                    shape.blockParams.push_back(shape.tokens[j].value);
                } else if (shape.tokens[j].type == TokenType::Underscore) {
                    shape.blockParams.push_back("_");
                }
                j++;
            }
        }
        return shape;
    }
    return shape; // Plain
}

// Lowers a scanned template's flat node list into a Kex function body,
// recursively reconstructing `if`/block-call nesting. See the file-level
// comment above for the algorithm and its known gaps.
struct Lowerer {
    const std::vector<TemplateNode>& nodes;
    bool htmlMode;
    SourceLocation blame;
    std::vector<semantic::Diagnostic>& diagnostics;
    bool ok = true;
    // Only ever incremented at the TOP level (see lowerScope's `topLevel`) —
    // nested scopes never name a fragment, so there is nothing to collide.
    int fragmentCounter = 0;

    auto freshFragName() -> std::string {
        return "__frag" + std::to_string(fragmentCounter++);
    }

    auto parseSlice(
        const std::vector<Token>& toks,
        std::size_t from,
        std::size_t to,
        const Token& eof,
        diag::Code noExpression,
        const char* what) -> ast::ExprPtr {
        std::vector<Token> slice(
            toks.begin() + static_cast<std::ptrdiff_t>(from),
            toks.begin() + static_cast<std::ptrdiff_t>(to));
        slice.push_back(eof);
        Parser parser(std::move(slice), "<template>");
        auto expr = parseOrDiagnose([&] { return parser.parseExpr(); });
        if (!expr || !parser.diagnostics().empty()) {
            ok = false;
            if (parser.diagnostics().empty()) {
                addError(diagnostics, blame, noExpression);
            } else {
                addTemplateParseError(
                    diagnostics, blame, parser.diagnostics().front(),
                    std::string("in a template ") + what);
            }
            return nullptr;
        }
        return expr;
    }

    auto parseHole(const std::string& text) -> ast::ExprPtr {
        Lexer lexer(text, "<template>");
        Parser parser(lexer.tokenizeAll(), "<template>");
        auto expr = parseOrDiagnose([&] { return parser.parseExpr(); });
        if (!expr || !parser.diagnostics().empty()) {
            ok = false;
            if (parser.diagnostics().empty()) {
                addError(
                    diagnostics, blame, diag::Code::TemplateHoleNotExpression, {{"text", text}});
            } else {
                addTemplateParseError(
                    diagnostics, blame, parser.diagnostics().front(),
                    "in a template hole `" + text + "`");
            }
            return nullptr;
        }
        return expr;
    }

    auto stringLiteral(std::string text) const -> ast::ExprPtr {
        auto e = std::make_unique<ast::Expr>();
        e->location = blame;
        e->kind = ast::StringLiteral{std::move(text), false};
        return e;
    }

    auto identifier(const std::string& name) const -> ast::ExprPtr {
        auto e = std::make_unique<ast::Expr>();
        e->location = blame;
        e->kind = ast::Identifier{name};
        return e;
    }

    // Top-level only: a `let name = value` statement, so a fragment can be
    // bound IN PLACE — preserving the template's own left-to-right order —
    // rather than deferred to scope's end. See lowerScope's `topLevel` for
    // why this is safe there and nowhere else.
    auto letStatement(const std::string& name, ast::ExprPtr value) const -> ast::ExprPtr {
        auto pattern = std::make_unique<ast::Pattern>();
        pattern->location = blame;
        pattern->kind = ast::VarPattern{name};
        auto e = std::make_unique<ast::Expr>();
        e->location = blame;
        e->kind = ast::LetExpr{std::move(pattern), std::move(value), std::nullopt};
        return e;
    }

    // Ordinary Kex string interpolation already show-converts every
    // splice — `wrapInShowCalls` in parser.cxx does exactly this for
    // hand-written `"${expr}"` — so a hole gets the same treatment here.
    auto showWrap(ast::ExprPtr expr) const -> ast::ExprPtr {
        auto call = std::make_unique<ast::Expr>();
        call->location = blame;
        ast::DotCall mc;
        mc.receiver = std::move(expr);
        mc.name = "showValue";
        call->kind = std::move(mc);
        return call;
    }

    auto htmlEscapeWrap(ast::ExprPtr expr) const -> ast::ExprPtr {
        auto receiver = std::make_unique<ast::Expr>();
        receiver->location = blame;
        receiver->kind = ast::UpperIdentifier{"Template"};
        auto call = std::make_unique<ast::Expr>();
        call->location = blame;
        ast::DotCall mc;
        mc.receiver = std::move(receiver);
        mc.name = "escapeHtml";
        mc.parenthesized = true;
        mc.args.push_back(std::move(expr));
        call->kind = std::move(mc);
        return call;
    }

    // One fragment: a plain run of Text/Interpolate/InterpolateRaw becomes
    // an interpolated-string AST node, built DIRECTLY — the Text portions
    // are the runtime bytes verbatim, needing no escaping at all, since this
    // never passes through source text.
    auto buildRun(const std::vector<TemplateNode>& run) -> ast::ExprPtr {
        ast::StringLiteral literal;
        literal.interpolating = true;
        std::string current;
        for (const auto& node : run) {
            if (node.kind == TemplateNode::Kind::Text) {
                current += node.text;
                continue;
            }
            literal.parts.push_back(current);
            current.clear();
            auto hole = parseHole(node.text);
            if (!hole) {
                hole = stringLiteral("");
            }
            auto wrapped = showWrap(std::move(hole));
            if (htmlMode && node.kind == TemplateNode::Kind::Interpolate) {
                wrapped = htmlEscapeWrap(std::move(wrapped));
            }
            literal.values.push_back(std::move(wrapped));
        }
        literal.parts.push_back(current);
        auto e = std::make_unique<ast::Expr>();
        e->location = blame;
        e->kind = std::move(literal);
        return e;
    }

    // `Substituter::walkChildren` (used below by collectFreeNames) walks an
    // if/lambda BRANCH body with a plain per-element loop, not its
    // shadow-tracking `body()` — a `let` inside a branch never enters
    // `shadowed` there. Naming each fragment (`let __fragN = ...`) hit
    // exactly that gap: the name "used" itself, one line down, inside the
    // very branch that bound it, so it looked free from outside. Rather
    // than change a walk the rest of this file already depends on, nested
    // scopes here never introduce a name at all — fragments are `+`-chained
    // directly as one expression. This does accept one narrow trade: a
    // hole referencing a name BEFORE a same-named `let` rebinds it, later
    // in the SAME nested branch, resolves to the rebound value instead of
    // the original — correct at the top level (summed immediately, before
    // any later `let` in the same scope), and rare enough elsewhere to
    // accept for v1.
    auto sumOf(std::vector<ast::ExprPtr> fragments) const -> ast::ExprPtr {
        if (fragments.empty()) {
            return stringLiteral("");
        }
        ast::ExprPtr acc = std::move(fragments.front());
        for (std::size_t i = 1; i < fragments.size(); i++) {
            auto e = std::make_unique<ast::Expr>();
            e->location = blame;
            e->kind = ast::BinaryOp{std::move(acc), TokenType::Plus, std::move(fragments[i])};
            acc = std::move(e);
        }
        return acc;
    }

    enum class Stop { End, Else, Elif, Eof };
    struct ScopeResult {
        std::vector<ast::ExprPtr> statements; // ends in the scope's summed value
        Stop stop = Stop::Eof;
        ast::ExprPtr elifCondition; // set only when stop == Elif
        std::size_t next = 0;       // index just past what this scope consumed
    };

    // Lowers one scope: everything from `start` up to (not including) the
    // Control node that closes it — its own "end", or an "else"/"elif" the
    // if-branch loop below is watching for. `let`/`var` and other
    // pass-through control regions stay their own statements, in source
    // order.
    //
    // `topLevel` (true ONLY for the outermost call, from
    // lowerTemplateFunction) decides how value-producing pieces (a plain
    // run, a nested `if`, a nested block call) are combined:
    //
    // - At the top level, each is bound to its own `let __fragN = ...`, IN
    //   PLACE among the pass-through statements — so free-variable
    //   discovery below (which walks in AST order) sees names in the same
    //   left-to-right order the template itself does, matching what a
    //   caller calling POSITIONALLY (kexhq/kex#309: named args are not
    //   safe here yet) would expect. `collectFreeNames` calls
    //   `Substituter::body()` directly on this scope's statement list,
    //   which DOES track `let`-shadowing correctly, so this is safe here.
    // - In a NESTED scope (an if-branch, a block body), the same pieces are
    //   instead collected and `+`-chained into one final trailing
    //   statement, never named. `Substituter::walkChildren` reaches a
    //   nested if/lambda body through a plain `each()`, not `body()` — a
    //   name bound inside one is never added to `shadowed` there, so a
    //   `let __fragN` at this level would look free from outside the very
    //   branch that bound it (this shipped once, then broke on `if`/`else`
    //   in the same template: kexhq/kex#171). Never naming anything in a
    //   nested scope sidesteps the gap entirely, at the cost of one narrow
    //   trade documented on `sumOf`.
    auto lowerScope(std::size_t start, bool topLevel) -> ScopeResult {
        std::vector<ast::ExprPtr> statements;
        std::vector<ast::ExprPtr> fragments;    // used when !topLevel
        std::vector<std::string> fragmentNames; // used when topLevel
        std::vector<TemplateNode> run;

        auto addFragment = [&](ast::ExprPtr value) {
            if (topLevel) {
                auto name = freshFragName();
                statements.push_back(letStatement(name, std::move(value)));
                fragmentNames.push_back(name);
            } else {
                fragments.push_back(std::move(value));
            }
        };
        auto finalValue = [&]() -> ast::ExprPtr {
            if (topLevel) {
                std::vector<ast::ExprPtr> refs;
                refs.reserve(fragmentNames.size());
                for (const auto& name : fragmentNames) {
                    refs.push_back(identifier(name));
                }
                return sumOf(std::move(refs));
            }
            return sumOf(std::move(fragments));
        };
        auto flushRun = [&]() {
            if (run.empty()) {
                return;
            }
            addFragment(buildRun(run));
            run.clear();
        };

        std::size_t i = start;
        while (i < nodes.size()) {
            const auto& node = nodes[i];
            if (node.kind == TemplateNode::Kind::Comment) {
                i++;
                continue;
            }
            if (node.kind != TemplateNode::Kind::Control) {
                run.push_back(node);
                i++;
                continue;
            }

            auto shape = classifyControl(node.text);
            switch (shape.kind) {
                case ControlKind::End:
                    flushRun();
                    statements.push_back(finalValue());
                    return {std::move(statements), Stop::End, nullptr, i + 1};

                case ControlKind::Else:
                    flushRun();
                    statements.push_back(finalValue());
                    return {std::move(statements), Stop::Else, nullptr, i + 1};

                case ControlKind::Elif: {
                    flushRun();
                    statements.push_back(finalValue());
                    auto cond = parseSlice(
                        shape.tokens, shape.keywordEnd, shape.tokens.size(), shape.eof,
                        diag::Code::TemplateElifConditionNotExpression, "elif condition");
                    return {std::move(statements), Stop::Elif, std::move(cond), i + 1};
                }

                case ControlKind::LetVar: {
                    flushRun();
                    auto stmt = parseSlice(
                        shape.tokens, 0, shape.tokens.size(), shape.eof,
                        diag::Code::TemplateLetVarRegionNotExpression, "let/var region");
                    if (stmt) {
                        statements.push_back(std::move(stmt));
                    }
                    i++;
                    break;
                }

                case ControlKind::If: {
                    flushRun();
                    auto cond = parseSlice(
                        shape.tokens, shape.keywordEnd, shape.tokens.size(), shape.eof,
                        diag::Code::TemplateIfConditionNotExpression, "if condition");
                    auto thenResult = lowerScope(i + 1, false);
                    ast::IfExpr ifExpr;
                    ifExpr.condition = cond ? std::move(cond) : stringLiteral("");
                    ifExpr.thenBody = std::move(thenResult.statements);

                    std::size_t cursor = thenResult.next;
                    Stop stop = thenResult.stop;
                    ast::ExprPtr elifCond = std::move(thenResult.elifCondition);
                    while (stop == Stop::Elif) {
                        auto branch = lowerScope(cursor, false);
                        ifExpr.elifs.emplace_back(
                            std::move(elifCond), std::move(branch.statements));
                        cursor = branch.next;
                        stop = branch.stop;
                        elifCond = std::move(branch.elifCondition);
                    }
                    bool hasElse = false;
                    if (stop == Stop::Else) {
                        auto branch = lowerScope(cursor, false);
                        ifExpr.elseBody = std::move(branch.statements);
                        cursor = branch.next;
                        stop = branch.stop;
                        hasElse = true;
                    }
                    if (stop != Stop::End) {
                        ok = false;
                        addError(diagnostics, blame, diag::Code::TemplateIfNoEnd);
                    }
                    // No else written: an if used as a value needs one on every
                    // arm, so an empty string stands in for "nothing here".
                    if (!hasElse) {
                        std::vector<ast::ExprPtr> empty;
                        empty.push_back(stringLiteral(""));
                        ifExpr.elseBody = std::move(empty);
                    }

                    auto e = std::make_unique<ast::Expr>();
                    e->location = blame;
                    e->kind = std::move(ifExpr);
                    addFragment(std::move(e));
                    i = cursor;
                    break;
                }

                case ControlKind::BlockOpener: {
                    flushRun();
                    auto prefix = parseSlice(
                        shape.tokens, 0, shape.blockOpenAt, shape.eof,
                        diag::Code::TemplateBlockCallNotExpression, "block call");
                    auto bodyResult = lowerScope(i + 1, false);
                    if (bodyResult.stop != Stop::End) {
                        ok = false;
                        addError(diagnostics, blame, diag::Code::TemplateBlockNoEnd);
                    }
                    ast::Lambda lambda;
                    for (const auto& p : shape.blockParams) {
                        lambda.params.push_back(ast::LambdaParam{p, std::nullopt});
                    }
                    lambda.body = std::move(bodyResult.statements);
                    auto lambdaExpr = std::make_unique<ast::Expr>();
                    lambdaExpr->location = blame;
                    lambdaExpr->kind = std::move(lambda);

                    bool attached = false;
                    if (prefix) {
                        if (auto* mc = std::get_if<ast::DotCall>(&prefix->kind)) {
                            mc->block = std::move(lambdaExpr);
                            attached = true;
                        } else if (auto* fc = std::get_if<ast::FunctionCall>(&prefix->kind)) {
                            fc->block = std::move(lambdaExpr);
                            attached = true;
                        }
                    }
                    if (!attached) {
                        ok = false;
                        addError(
                            diagnostics, blame, diag::Code::TemplateBlockNotCall,
                            {{"text", node.text}});
                        i = bodyResult.next;
                        break;
                    }

                    auto join = std::make_unique<ast::Expr>();
                    join->location = blame;
                    ast::DotCall joinCall;
                    joinCall.receiver = std::move(prefix);
                    joinCall.name = "join";
                    joinCall.parenthesized = true;
                    joinCall.args.push_back(stringLiteral(""));
                    join->kind = std::move(joinCall);

                    addFragment(std::move(join));
                    i = bodyResult.next;
                    break;
                }

                case ControlKind::Plain: {
                    flushRun();
                    if (!shape.tokens.empty()) {
                        auto stmt = parseSlice(
                            shape.tokens, 0, shape.tokens.size(), shape.eof,
                            diag::Code::TemplateControlRegionNotExpression, "control region");
                        if (stmt) {
                            statements.push_back(std::move(stmt));
                        }
                    }
                    i++;
                    break;
                }
            }
        }
        flushRun();
        statements.push_back(finalValue());
        return {std::move(statements), Stop::Eof, nullptr, i};
    }
};

// Every bare Identifier the lowered body references that it does not itself
// bind — see the file-level comment for what this does and does not catch.
// Reuses Substituter purely for its traversal (empty constants map, onSlot
// only records and never claims), so lambda-param and let-shadowing come
// from the same, already-correct logic the rest of this file relies on.
auto collectFreeNames(std::vector<ast::ExprPtr>& body) -> std::vector<std::string> {
    std::vector<std::string> ordered;
    std::unordered_set<std::string> seen;
    Constants none;
    std::vector<semantic::Diagnostic> unused;
    Substituter walker{none, unused, {}, {}, {}};
    walker.onSlot = [&](ast::ExprPtr& slot) -> bool {
        if (slot) {
            if (const auto* id = std::get_if<ast::Identifier>(&slot->kind)) {
                if (!walker.shadowed.count(id->name) && seen.insert(id->name).second) {
                    ordered.push_back(id->name);
                }
            }
        }
        return false;
    };
    walker.body(body);
    return ordered;
}

// A `params:` entry's type half, parsed the same way an ordinary function
// parameter's `: Type` annotation would be. Reports through `diagnostics`
// and returns null on a malformed type — the same treatment a hole or a
// control region's Kex gets elsewhere in this file.
auto parseParamType(
    const std::string& text,
    const SourceLocation& blame,
    std::vector<semantic::Diagnostic>& diagnostics) -> ast::TypeExprPtr {
    Lexer lexer(text, "<template>");
    Parser parser(lexer.tokenizeAll(), "<template>");
    auto type = parseOrDiagnose([&] { return parser.parseTypeExpr(); });
    if (!type || !parser.diagnostics().empty()) {
        if (parser.diagnostics().empty()) {
            addError(diagnostics, blame, diag::Code::TemplateParamNotType, {{"text", text}});
        } else {
            addTemplateParseError(
                diagnostics, blame, parser.diagnostics().front(),
                "in a template's `params:` frontmatter, `" + text + "` is not a type");
        }
        return nullptr;
    }
    return type;
}

struct LoweredTemplate {
    std::unique_ptr<ast::FunctionDef> function;
    ast::ExprPtr reference;
};

auto lowerTemplateFunction(
    bool htmlMode,
    const std::string& source,
    const SourceLocation& blame,
    const std::string& namePrefix,
    int& counter,
    std::chrono::milliseconds timeout,
    std::vector<semantic::Diagnostic>& diagnostics) -> std::optional<LoweredTemplate> {
    std::vector<TemplateNode> nodes;
    std::vector<ExplicitParam> explicitParams;
    ScanFailure error;
    if (!scanTemplateSource(source, timeout, nodes, explicitParams, error)) {
        addError(diagnostics, blame, error.code, std::move(error.args));
        return std::nullopt;
    }

    Lowerer lowerer{nodes, htmlMode, blame, diagnostics};
    auto result = lowerer.lowerScope(0, true);
    if (!lowerer.ok) {
        return std::nullopt;
    }
    if (result.stop != Lowerer::Stop::Eof) {
        // Template.scan only ever emits a bare Control("end") for one this
        // pass itself opened (an if or a block), both of which consume
        // their own "end" above — so reaching here means a stray
        // "end"/"else"/"elif" the pass never opened, i.e. the template's
        // control regions do not balance.
        addError(diagnostics, blame, diag::Code::TemplateUnbalanced);
        return std::nullopt;
    }

    // Inference gives names only (untyped, left to unify from call sites);
    // `params:` frontmatter gives both — see ExplicitParam.
    std::vector<ExplicitParam> paramList = explicitParams;
    if (paramList.empty()) {
        for (auto& name : collectFreeNames(result.statements)) {
            paramList.push_back({std::move(name), ""});
        }
    }

    auto fn = std::make_unique<ast::FunctionDef>();
    fn->location = blame;
    fn->name = namePrefix + std::to_string(counter++);
    ast::FunctionClause clause;
    clause.hasParamList = true;
    bool typesOk = true;
    for (const auto& p : paramList) {
        ast::Param param;
        param.name = p.name;
        if (!p.type.empty()) {
            // NOT `param.type = parseParamType(...)`: assigning a null
            // TypeExprPtr into the optional would leave it ENGAGED around a
            // null pointer (`param.type.has_value()` true, `*param.type`
            // a null-pointer dereference downstream) rather than empty —
            // exactly backwards from what a failed parse should produce.
            auto parsed = parseParamType(p.type, blame, diagnostics);
            if (parsed) {
                param.type = std::move(parsed);
            } else {
                typesOk = false;
            }
        }
        clause.params.push_back(std::move(param));
    }
    if (!typesOk) {
        return std::nullopt;
    }
    clause.body = std::move(result.statements);
    fn->clauses.push_back(std::move(clause));

    auto reference = std::make_unique<ast::Expr>();
    reference->location = blame;
    reference->kind = ast::CurryExpr{fn->name, false, {}, ""};

    return LoweredTemplate{std::move(fn), std::move(reference)};
}

struct TemplateCallFolder {
    std::vector<semantic::Diagnostic>& diagnostics;
    std::chrono::milliseconds timeout;
    std::vector<std::unique_ptr<ast::FunctionDef>> generated;
    std::string namePrefix;
    int counter = 0;
    bool ok = true;

    static auto isTemplateReceiver(const ast::Expr& expr) -> bool {
        const auto* upper = std::get_if<ast::UpperIdentifier>(&expr.kind);
        return upper && upper->name == "Template";
    }

    auto claim(ast::ExprPtr& slot) -> bool {
        if (!slot) {
            return false;
        }
        auto* call = std::get_if<ast::DotCall>(&slot->kind);
        if (!call || !call->receiver || !isTemplateReceiver(*call->receiver)) {
            return false;
        }
        bool htmlMode;
        if (call->name == "text") {
            htmlMode = false;
        } else if (call->name == "html") {
            htmlMode = true;
        } else {
            return false;
        }

        if (call->args.size() != 1 || !call->namedArgs.empty() || call->block) {
            addError(
                diagnostics, slot->location, diag::Code::TemplateArity, {{"function", call->name}});
            ok = false;
            return true;
        }
        auto known = knownText(*call->args[0]);
        if (!known) {
            addError(
                diagnostics, slot->location, diag::Code::TemplateSourceNotKnown,
                {{"function", call->name}});
            ok = false;
            return true;
        }

        auto lowered = lowerTemplateFunction(
            htmlMode, *known, slot->location, namePrefix, counter, timeout, diagnostics);
        if (!lowered) {
            ok = false;
            return true;
        }
        generated.push_back(std::move(lowered->function));
        slot = std::move(lowered->reference);
        return true;
    }
};

// Runs TemplateCallFolder over the whole program, exactly like foldEmbeds:
// every function/`make` function/`main` body, `compiled do` or not,
// unconditional on the program having any `compiled` block at all.
// Every file is expanded on its own — a dependency module before it is merged
// into the entry program (see resolveBeamDeps) — so a counter alone would name
// the first template of EACH file `__kexTemplate0`, and after the merge the
// entry's `~__kexTemplate0` could bind to a dependency's function. A stable
// FNV-1a of the source path keeps each file's names apart and the output
// deterministic for a given path (kexhq/kex#385).
auto templateNamePrefix(const std::string& sourcePath) -> std::string {
    if (sourcePath.empty()) {
        return "__kexTemplate";
    }
    std::uint32_t hash = 2166136261u;
    for (unsigned char c : sourcePath) {
        hash ^= c;
        hash *= 16777619u;
    }
    char digits[9];
    std::snprintf(digits, sizeof digits, "%08x", hash);
    return std::string("__kexTemplate_") + digits + "_";
}

//
// `counter` carries over between calls: templates are folded once before
// generation and again after it, and the second pass must not reuse a name.
auto foldTemplates(
    ast::Program& program,
    std::vector<semantic::Diagnostic>& diagnostics,
    const ExpandOptions& options,
    int& counter) -> bool {
    TemplateCallFolder folder{
        diagnostics, options.timeout, {}, templateNamePrefix(options.sourcePath), counter, true};
    struct CounterSync {
        TemplateCallFolder& folder;
        int& counter;
        ~CounterSync() {
            counter = folder.counter;
        }
    } sync{folder, counter};
    Constants none;
    Substituter walk{none, diagnostics, {}, {}, {}};
    walk.onSlot = [&](ast::ExprPtr& slot) { return folder.claim(slot); };
    // Each generated function joins the module its template is written in:
    // appended to the program's top level instead, a `params: [card: Card]`
    // lost that module's scope, `Card` no longer named its record, and a
    // `card.name` read became a call to a same-named prelude function
    // (kexhq/kex#533).
    auto foldScope = [&](auto&& self, auto& items) -> void {
        walkScopeBodies(items, [&](auto& target) { walk.scopeBody(target); });
        for (auto& fn : folder.generated) {
            items.push_back(std::move(fn));
        }
        folder.generated.clear();
        for (auto& item : items) {
            if (auto* mod = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item)) {
                if (*mod) {
                    self(self, (*mod)->body);
                }
            }
        }
    };
    foldScope(foldScope, program.items);
    return folder.ok;
}

struct ChainCollapser {
    const CompiledNames& compiled;

    // A claimed expression, and the runtime names it is allowed to carry
    // without knowing. Outermost only: claiming stops the walk from
    // descending, so a nested call is never collected separately.
    struct Candidate {
        ast::ExprPtr* slot;
        std::vector<std::string> names;      // index -> name, as written
        std::vector<const ast::Expr*> exprs; // index -> what it stands for
    };
    std::vector<Candidate> candidates;

    // Free names seen during the current claim attempt. Mutable because
    // `isStatic` is logically a query and is called from const context, but
    // has to report what it let through — a name is only "static" here on the
    // promise that the caller turns it into a placeholder.
    mutable std::vector<std::string> freeNames;
    mutable std::vector<const ast::Expr*> freeExprs;

    // Expressions a previous round claimed and could not evaluate. Skipping
    // them lets the walk descend INTO a failed chain and collapse whatever
    // part of it does work — without this, one unresolvable `.emit()` at the
    // top costs every static call underneath it.
    const std::unordered_set<const ast::Expr*>* rejected = nullptr;

    // A bare `Foo` in receiver position is a MODULE or TYPE qualifier, not a
    // value — `SQL.select(...)`. Accepted there and nowhere else: treating it
    // as a value would let a top-level binding be baked in, which is exactly
    // what must keep happening at runtime.
    static auto qualifierPath(const ast::Expr& expr, std::string& out) -> bool {
        if (const auto* upper = std::get_if<ast::UpperIdentifier>(&expr.kind)) {
            out = upper->name;
            return true;
        }
        const auto* call = std::get_if<ast::DotCall>(&expr.kind);
        if (!call || !call->receiver || !call->args.empty() || !call->namedArgs.empty() ||
            call->block || call->parenthesized) {
            return false;
        }
        if (!qualifierPath(*call->receiver, out)) {
            return false;
        }
        out += "." + call->name;
        return true;
    }

    auto allStatic(const std::vector<ast::ExprPtr>& list) const -> bool {
        for (const auto& item : list) {
            if (!item || !isStatic(*item)) {
                return false;
            }
        }
        return true;
    }
    auto allStatic(const std::vector<std::pair<std::string, ast::ExprPtr>>& list) const -> bool {
        for (const auto& [_, item] : list) {
            if (!item || !isStatic(*item)) {
                return false;
            }
        }
        return true;
    }
    auto allStatic(const std::vector<ast::RecordEntry>& list) const -> bool {
        for (const auto& entry : list) {
            if (!entry.value || !isStatic(*entry.value)) {
                return false;
            }
        }
        return true;
    }

    // Is this expression's value determined at compile time, treating any
    // free runtime name as a PLACEHOLDER it may carry but not compute with?
    //
    // By the time collapse runs, every compiled constant is already a literal,
    // so a lower-case name left standing is a runtime binding. It does not
    // disqualify the expression — it is recorded, bound to a placeholder in
    // the sandbox, and reified back to itself if it survives into the result.
    // If the builder actually USES it, evaluation throws PlaceholderMisuse and
    // the whole expression falls back to runtime.
    //
    // `UpperIdentifier` is a placeholder too, but only where it cannot be a
    // qualifier — never in receiver position, which `isCollapsible` checks
    // separately. Telling `Foo` the binding from `Foo` the module apart needs
    // name resolution this pass runs before, so the sandbox settles it instead:
    // bind it as a placeholder and let the attempt fail if the builder needed
    // the real thing. A nullary variant written in the source, like `None`,
    // loses a little precision that way; one a compiled constant was inlined
    // with is marked (`reifiedConstructor`) and is known.
    auto isStatic(const ast::Expr& expr) const -> bool {
        return std::visit(
            [&](const auto& node) -> bool {
                using T = std::decay_t<decltype(node)>;
                if constexpr (
                    std::is_same_v<T, ast::Identifier> || std::is_same_v<T, ast::UpperIdentifier>) {
                    // A variant inlined from a compiled constant is itself.
                    if constexpr (std::is_same_v<T, ast::UpperIdentifier>) {
                        if (node.reifiedConstructor) {
                            return true;
                        }
                    }
                    for (const auto& seen : freeNames) {
                        if (seen == node.name) {
                            return true;
                        }
                    }
                    freeNames.push_back(node.name);
                    freeExprs.push_back(&expr);
                    return true;
                } else if constexpr (
                    std::is_same_v<T, ast::IntLiteral> || std::is_same_v<T, ast::FloatLiteral> ||
                    std::is_same_v<T, ast::CharLiteral> || std::is_same_v<T, ast::BoolLiteral> ||
                    std::is_same_v<T, ast::AtomLiteral>) {
                    return true;
                } else if constexpr (std::is_same_v<T, ast::StringLiteral>) {
                    // `interpolating` is set for every double-quoted string,
                    // whether or not it contains a `${...}` — so it is not the
                    // question. What matters is whether anything is embedded,
                    // and whether that is itself known.
                    if (!node.interpolating) {
                        return true;
                    }
                    // Already pre-split into parts/values.
                    if (!node.parts.empty()) {
                        return allStatic(node.values);
                    }
                    // Still raw text. No `${` means nothing to look up; with
                    // one, the reference is invisible from here and the string
                    // has to count as unknown.
                    return node.value.find("${") == std::string::npos;
                } else if constexpr (std::is_same_v<T, ast::ListExpr>) {
                    return !node.rest && allStatic(node.elements);
                } else if constexpr (std::is_same_v<T, ast::TupleExpr>) {
                    return allStatic(node.elements);
                } else if constexpr (std::is_same_v<T, ast::RecordConstruction>) {
                    return allStatic(node.fields);
                } else if constexpr (std::is_same_v<T, ast::MapExpr>) {
                    for (const auto& entry : node.entries) {
                        if (!entry.key || !isStatic(*entry.key) || !entry.value ||
                            !isStatic(*entry.value)) {
                            return false;
                        }
                    }
                    return true;
                } else if constexpr (std::is_same_v<T, ast::BinaryOp>) {
                    return node.left && node.right && isStatic(*node.left) && isStatic(*node.right);
                } else if constexpr (std::is_same_v<T, ast::UnaryOp>) {
                    return node.operand && isStatic(*node.operand);
                } else if constexpr (
                    std::is_same_v<T, ast::DotCall> || std::is_same_v<T, ast::FunctionCall>) {
                    // `id.as(String)` only retags, statically: what it holds
                    // is what `id` holds, so it is known when `id` is. The
                    // argument names a type, not a runtime value.
                    if constexpr (std::is_same_v<T, ast::DotCall>) {
                        if (node.reifiedConstructor) {
                            return allStatic(node.args);
                        }
                        if (node.name == "as" && node.receiver && node.args.size() == 1 &&
                            node.namedArgs.empty() && !node.block && node.args[0] &&
                            std::holds_alternative<ast::UpperIdentifier>(node.args[0]->kind)) {
                            return isStatic(*node.receiver);
                        }
                    }
                    // Only a call into compiled code counts: an ordinary
                    // runtime call on literals stays where the author put it.
                    return isCollapsible(expr);
                } else {
                    return false;
                }
            },
            expr.kind);
    }

    auto isCollapsible(const ast::Expr& expr) const -> bool {
        if (const auto* call = std::get_if<ast::DotCall>(&expr.kind)) {
            if (call->block || !call->receiver) {
                return false;
            }
            std::string owner;
            const bool qualified = qualifierPath(*call->receiver, owner);
            const bool isCompiled =
                qualified ? compiled.qualified.count(qualifiedName(owner, call->name)) > 0
                          : compiled.makeFunctions.count(call->name) > 0;
            if (!isCompiled) {
                return false;
            }
            const bool receiverKnown = qualified || isStatic(*call->receiver);
            return receiverKnown && allStatic(call->args) && allStatic(call->namedArgs);
        }
        if (const auto* call = std::get_if<ast::FunctionCall>(&expr.kind)) {
            const auto dot = call->name.rfind('.');
            const bool isCompiled =
                dot == std::string::npos
                    ? compiled.functions.count(call->name) > 0
                    : compiled.qualified.count(
                          qualifiedName(call->name.substr(0, dot), call->name.substr(dot + 1))) > 0;
            if ((!isCompiled && !call->reifiedConstructor) || call->block) {
                return false;
            }
            return allStatic(call->args) && allStatic(call->namedArgs);
        }
        return false;
    }

    // Does this expression call into compiled code ANYWHERE inside it?
    //
    // The gate that stops collapse from claiming expressions it has no
    // business touching: `[1, 2, 3]` is static, but "evaluating" it would just
    // rebuild the literal it already is. Only walks the shapes `isStatic`
    // accepts, since it is never asked about anything else.
    auto callsCompiled(const ast::Expr& expr) const -> bool {
        if (isCollapsible(expr)) {
            return true;
        }
        return std::visit(
            [&](const auto& node) -> bool {
                using T = std::decay_t<decltype(node)>;
                auto anyOf = [&](const auto& list) {
                    for (const auto& item : list) {
                        if (item && callsCompiled(*item)) {
                            return true;
                        }
                    }
                    return false;
                };
                if constexpr (
                    std::is_same_v<T, ast::ListExpr> || std::is_same_v<T, ast::TupleExpr>) {
                    return anyOf(node.elements);
                } else if constexpr (std::is_same_v<T, ast::RecordConstruction>) {
                    for (const auto& field : node.fields) {
                        if (field.value && callsCompiled(*field.value)) {
                            return true;
                        }
                    }
                    return false;
                } else if constexpr (std::is_same_v<T, ast::MapExpr>) {
                    for (const auto& entry : node.entries) {
                        if ((entry.key && callsCompiled(*entry.key)) ||
                            (entry.value && callsCompiled(*entry.value))) {
                            return true;
                        }
                    }
                    return false;
                } else if constexpr (std::is_same_v<T, ast::StringLiteral>) {
                    return anyOf(node.values);
                } else if constexpr (std::is_same_v<T, ast::BinaryOp>) {
                    return (node.left && callsCompiled(*node.left)) ||
                           (node.right && callsCompiled(*node.right));
                } else if constexpr (std::is_same_v<T, ast::UnaryOp>) {
                    return node.operand && callsCompiled(*node.operand);
                } else {
                    return false;
                }
            },
            expr.kind);
    }

    // What gets collapsed: any expression whose value is fully determined AND
    // which reaches compiled code at least once.
    //
    // Deliberately wider than "the terminal of a call chain", which was the
    // first rule: it left `"0 " + Css.px(24)` building at runtime, both
    // operands literal and the result decidable, purely because the outermost
    // node was a `+` rather than a call. `isStatic` already computes the
    // property that matters; the chain shape never did.
    auto claim(ast::ExprPtr& slot) -> bool {
        if (!slot) {
            return false;
        }
        if (rejected && rejected->count(slot.get())) {
            return false;
        }
        freeNames.clear();
        freeExprs.clear();
        if (!isStatic(*slot) || !callsCompiled(*slot)) {
            return false;
        }
        candidates.push_back({&slot, freeNames, freeExprs});
        return true;
    }
};

// Points a sandbox at the build's module roots, so a `using` inside the
// program being expanded finds the same modules compilation does.
auto useModuleRoots(interpreter::Evaluator& evaluator, const ExpandOptions& options) -> void {
    if (options.moduleRoots.empty()) {
        return;
    }
    auto roots = effectiveModuleRoots(options.moduleRoots);
    evaluator.setModuleRoots(std::move(roots));
}

// What was read of files, each kept while the file is as it was and so are
// the files the reading depended on. A build reads each once; a language
// server lives on while they are edited.
template <typename Value>
class ReadFiles {
public:
    auto find(const std::string& path) const -> const Value* {
        const auto found = m_kept.find(path);
        if (found == m_kept.end() ||
            !std::ranges::all_of(found->second->stamps, [](const auto& stamp) {
                return fileStamp(stamp.first) == stamp.second;
            })) {
            return nullptr;
        }
        return &found->second->value;
    }

    // `stamp` is the file's from before it was read.
    auto keep(
        const std::string& path,
        std::string stamp,
        Value value,
        const std::set<std::string>& dependencies = {}) -> const Value& {
        auto entry = std::make_unique<Entry>();
        entry->value = std::move(value);
        for (const auto& file : dependencies) {
            entry->stamps.emplace(file, fileStamp(file));
        }
        entry->stamps.insert_or_assign(path, std::move(stamp));
        auto& kept = m_kept[path];
        if (kept) {
            // Someone further up may still be reading the old one.
            m_replaced.push_back(std::move(kept));
        }
        kept = std::move(entry);
        return kept->value;
    }

private:
    struct Entry {
        Value value;
        std::map<std::string, std::string> stamps;
    };
    std::unordered_map<std::string, std::unique_ptr<Entry>> m_kept;
    std::vector<std::unique_ptr<Entry>> m_replaced;
};

// ADT constructors are pure value builders. Reified constants use their
// module-qualified spelling even when the current source file does not import
// that module directly. Recognize those calls so a query chain containing a
// reified schema record can still be folded through to its SQL statement.
auto constructorsInFile(const std::string& path) -> const std::unordered_set<std::string>& {
    noteDependency(path);
    static ReadFiles<std::unordered_set<std::string>> seen;
    if (const auto* found = seen.find(path)) {
        return *found;
    }
    auto stamp = fileStamp(path);
    std::unordered_set<std::string> names;
    try {
        std::ifstream input(path);
        std::stringstream source;
        source << input.rdbuf();
        Lexer lexer(source.str(), path);
        Parser parser(lexer.tokenizeAll(), path);
        auto program = parser.parseProgram();
        if (parser.diagnostics().empty()) {
            auto scanType = [&](const ast::TypeDef& type, const std::string& scope) {
                if (!type.variants || type.isDistinct || kex::isTransparentTypeAlias(type) ||
                    kex::isTypeUnion(type)) {
                    return;
                }
                for (const auto& variant : *type.variants) {
                    if (!variant) {
                        continue;
                    }
                    const ast::TypeName* name = std::get_if<ast::TypeName>(&variant->kind);
                    if (const auto* generic = std::get_if<ast::GenericType>(&variant->kind)) {
                        name = &generic->name;
                    }
                    if (name && !name->parts.empty()) {
                        names.insert(qualifiedName(scope, name->parts.back()));
                    }
                }
            };
            for (const auto& item : program.items) {
                if (const auto* mod = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item);
                    mod && *mod) {
                    for (const auto& entry : (*mod)->body) {
                        if (const auto* type = std::get_if<std::unique_ptr<ast::TypeDef>>(&entry);
                            type && *type) {
                            scanType(**type, (*mod)->name);
                        }
                    }
                } else if (const auto* type = std::get_if<std::unique_ptr<ast::TypeDef>>(&item);
                           type && *type) {
                    scanType(**type, "");
                }
            }
        }
    } catch (const std::exception&) {}
    return seen.keep(path, std::move(stamp), std::move(names));
}

// The `compiled do` names declared in one module's file, read once per path:
// a module is `using`-ed by many files of a build, and every one of them asks.
// A file that does not parse declares nothing here — compiling it reports why.
auto compiledNamesInFile(const std::string& path) -> const CompiledNames& {
    noteDependency(path);
    static ReadFiles<CompiledNames> seen;
    if (const auto* found = seen.find(path)) {
        return *found;
    }
    auto stamp = fileStamp(path);
    CompiledNames names;
    try {
        std::ifstream input(path);
        std::stringstream source;
        source << input.rdbuf();
        Lexer lexer(source.str(), path);
        Parser parser(lexer.tokenizeAll(), path);
        names = compiledNames(parser.parseProgram());
    } catch (const std::exception&) {}
    return seen.keep(path, std::move(stamp), std::move(names));
}

// Adds the compiled names of the modules `program` uses, as `program` calls
// them, so that a builder declared in another module's `compiled do`
// collapses here too, not only in the file that declares it. A module's
// `Mod::fn` is known by its full name, by `Alias::fn` under `as: Alias`, and
// as a bare `fn` where `using Mod` brings it in unqualified — every name, or
// those `only:` names, less the `except:` ones. Functions of a compiled `make`
// are found by their receiver, wherever it was made, so they come as they are.
//
// Only recognition is widened. The sandbox already loads a used module from
// the same roots, and still decides by trying: a name recognized here that
// cannot be evaluated is kept for runtime, as any other.
auto addImportedCompiledNames(
    const ast::Program& program, const ExpandOptions& options, CompiledNames& into) -> void {
    auto roots = effectiveModuleRoots(options.moduleRoots);
    const module::Resolver resolver(roots);

    auto add = [&](const ast::UsingBlock& use, const std::string& scope) {
        std::string name = use.module.dotted();
        const auto resolved = resolver.resolve(name, scope);
        if (!resolved) {
            return;
        }
        const auto& theirs = compiledNamesInFile(resolved->path);
        const auto prefix = resolved->moduleName + std::string(kex::mangle::kSeparator);
        for (const auto& identity : theirs.qualified) {
            if (identity.rfind(prefix, 0) != 0) {
                continue;
            }
            const auto bare = identity.substr(prefix.size());
            if (kex::mangle::hasScope(bare)) {
                continue;
            }
            into.qualified.insert(identity);
            if (name != resolved->moduleName) {
                into.qualified.insert(qualifiedName(name, bare));
            }
            if (use.alias) {
                into.qualified.insert(qualifiedName(*use.alias, bare));
                continue;
            }
            const auto& only = use.onlyNames;
            const auto& except = use.exceptNames;
            const bool brought = only.empty()
                                     ? std::find(except.begin(), except.end(), bare) == except.end()
                                     : std::find(only.begin(), only.end(), bare) != only.end();
            if (brought) {
                into.functions.insert(bare);
            }
        }
        into.makeFunctions.insert(theirs.makeFunctions.begin(), theirs.makeFunctions.end());
    };

    auto scan = [&](auto&& self, const auto& items, const std::string& scope) -> void {
        for (const auto& item : items) {
            if (const auto* use = std::get_if<std::unique_ptr<ast::UsingBlock>>(&item)) {
                if (*use) {
                    add(**use, scope);
                }
            } else if (const auto* mod = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item)) {
                if (*mod) {
                    self(self, (*mod)->body, (*mod)->name);
                }
            }
        }
    };
    scan(scan, program.items, std::string{});

    // A reified value can mention a constructor of a module the file does
    // not `using` itself. Resolve only actual ADT declarations; an arbitrary
    // module function must never be evaluated just because it has no args.
    Constants none;
    std::vector<semantic::Diagnostic> unused;
    // Each owner once: a merged program writes `List.map` and `Grants.over`
    // thousands of times, and every lookup asks the file system again.
    std::unordered_map<std::string, std::optional<module::Resolution>> owners;
    Substituter finder{none, unused, {}, {}, {}};
    finder.onSlot = [&](ast::ExprPtr& slot) {
        const auto* call = std::get_if<ast::DotCall>(&slot->kind);
        std::string owner;
        if (call && call->receiver && finder.qualifierPath(*call->receiver, owner)) {
            auto [cached, fresh] = owners.try_emplace(owner);
            if (fresh) {
                cached->second = resolver.resolve(owner, "");
            }
            if (const auto& resolved = cached->second) {
                const auto identity = qualifiedName(resolved->moduleName, call->name);
                if (constructorsInFile(resolved->path).count(identity)) {
                    into.qualified.insert(qualifiedName(owner, call->name));
                }
            }
        }
        return false;
    };
    walkBodies(program.items, [&](auto& target) {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, ast::FunctionDef>) {
            finder.functionBody(target);
        } else {
            finder.substitute(target);
        }
    });
}

// What one round of collapsing a file decided (setReuseCollapses): for each
// candidate, in the round's order, the literal it became or why it stayed a
// runtime chain. Keyed by the file, the round, and the places of its
// candidates in order: expanding the same file again walks the same
// candidates in the same order, so a matching key is the same round. A place
// alone would not do — the clones a `let %name` template generates share
// theirs, and so do the parts of a literal an earlier round wrote.
struct CollapseOutcome {
    ast::ExprPtr literal;
    std::string why;
};

// A round as this process keeps it, with the files it was made from: an
// expansion answered from here repeats them (noteDependencies), as it
// would have by evaluating the round itself.
struct MemoRound {
    std::vector<CollapseOutcome> outcomes;
    std::set<std::string> dependencies;
};

auto collapseMemo() -> std::unordered_map<std::string, MemoRound>& {
    static std::unordered_map<std::string, MemoRound> memo;
    return memo;
}

// The file is named canonically: the build and a sandbox reach the same
// module through different roots, and so by differently spelled paths.
auto collapseRoundKey(
    const std::string& file, int round, const std::vector<ChainCollapser::Candidate>& candidates)
    -> std::string {
    std::string key = file + "#" + std::to_string(round);
    // With each candidate's own file: a program with dependencies merged
    // into it collapses their code too.
    for (const auto& candidate : candidates) {
        key += ":" + std::string((*candidate.slot)->location.file) + "@" +
               std::to_string((*candidate.slot)->location.startOffset) + "-" +
               std::to_string((*candidate.slot)->location.endOffset);
    }
    return key;
}

// --- Collapses kept between builds ------------------------------------------
//
// A round the in-process memo cannot answer may have been decided by an
// earlier build: under the same key, with every file it was made from as it
// was then. Kept are the VALUES the sandbox computed, not the literals they
// became, and they are reified again on the way back in: a placeholder is an
// index into the round's own candidates, and its expression is taken from
// the program as it stands, with its own location. Only values with a
// literal form are kept; anything else is decided again each build.
// Compile-time code cannot reach outside the program (it is refused:
// interpreter::CompileTimeEffect), so the files a round lists are all it was
// made from.

// One round as an entry holds it.
struct StoredRound {
    std::vector<std::pair<std::string, std::string>> dependencies; // path, stamp
    RecordLayouts layouts;
    std::unordered_map<std::string, std::string> modules;
    RecordRetags retags;
    struct Outcome {
        interpreter::ValuePtr value; // null: stayed a runtime chain
        // How the value itself takes its static type back (RecordRetags).
        std::string retag;
        std::string why;
    };
    std::vector<Outcome> outcomes;
};

// See fileStamp.
auto dependencyStamp(const std::string& path) -> std::string {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto status = fs::status(path, ec);
    if (ec || !fs::exists(status)) {
        return "-";
    }
    const auto modified = fs::last_write_time(path, ec).time_since_epoch().count();
    if (ec) {
        return "-";
    }
    if (fs::is_directory(status)) {
        return "d" + std::to_string(static_cast<long long>(modified));
    }
    const auto size = fs::file_size(path, ec);
    if (ec) {
        return "-";
    }
    return std::to_string(static_cast<unsigned long long>(size)) + ":" +
           std::to_string(static_cast<long long>(modified));
}

// A value in the entry's notation, a one-letter kind and what it holds, or
// false for one with no literal form. The record types and sum types it
// names are collected with the layouts and modules reifying it will need.
auto writeStoredValue(
    std::ostream& out,
    const interpreter::ValuePtr& value,
    const RecordLayouts& layouts,
    const std::unordered_map<std::string, std::string>& modules,
    const RecordRetags& retags,
    StoredRound& into) -> bool {
    if (!value) {
        return false;
    }
    auto list = [&](char kind, const auto& elements) {
        out << kind << elements.size() << " ";
        for (const auto& element : elements) {
            if (!writeStoredValue(out, element, layouts, modules, retags, into)) {
                return false;
            }
        }
        return true;
    };
    return std::visit(
        [&](const auto& node) -> bool {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, interpreter::PlaceholderValue>) {
                // The stored form has no room for a retag; such a result is
                // simply not cached.
                if (!node.retags.empty()) {
                    return false;
                }
                out << "P" << node.index << " ";
                writeCachedString(out, node.name);
            } else if constexpr (std::is_same_v<T, interpreter::UnitValue>) {
                out << "U";
            } else if constexpr (std::is_same_v<T, interpreter::IntValue>) {
                out << "I";
                writeCachedString(out, std::to_string(node.value));
            } else if constexpr (std::is_same_v<T, interpreter::BigIntValue>) {
                out << "N";
                writeCachedString(out, node.value.get_str());
            } else if constexpr (std::is_same_v<T, interpreter::FloatValue>) {
                // Exactly, as its bits: no decimal round trip to lose any.
                std::uint64_t bits = 0;
                std::memcpy(&bits, &node.value, sizeof bits);
                out << "F" << bits << " ";
            } else if constexpr (std::is_same_v<T, interpreter::StringValue>) {
                out << "S";
                writeCachedString(out, node.value);
            } else if constexpr (std::is_same_v<T, interpreter::CharValue>) {
                out << "C" << static_cast<std::uint32_t>(node.value) << " ";
            } else if constexpr (std::is_same_v<T, interpreter::BoolValue>) {
                out << (node.value ? "T" : "B");
            } else if constexpr (std::is_same_v<T, interpreter::AtomValue>) {
                out << "A";
                writeCachedString(out, node.name);
            } else if constexpr (std::is_same_v<T, interpreter::ListValue>) {
                return list('L', node.elements);
            } else if constexpr (std::is_same_v<T, interpreter::TupleValue>) {
                return list('X', node.elements);
            } else if constexpr (std::is_same_v<T, interpreter::MapValue>) {
                out << "M" << node.entries.size() << " ";
                for (const auto& [key, mapped] : node.entries) {
                    if (!writeStoredValue(out, key, layouts, modules, retags, into) ||
                        !writeStoredValue(out, mapped, layouts, modules, retags, into)) {
                        return false;
                    }
                }
            } else if constexpr (std::is_same_v<T, interpreter::RecordValue>) {
                // In name order, so the same record writes the same entry.
                std::vector<const std::string*> names;
                for (const auto& [field, _] : node.fields) {
                    names.push_back(&field);
                }
                std::sort(
                    names.begin(), names.end(),
                    [](const std::string* a, const std::string* b) { return *a < *b; });
                out << "R";
                writeCachedString(out, node.typeName);
                out << names.size() << " ";
                for (const auto* field : names) {
                    writeCachedString(out, *field);
                    if (!writeStoredValue(
                            out, node.fields.at(*field), layouts, modules, retags, into)) {
                        return false;
                    }
                }
                // valueToLiteral looks a layout up by the full name, then
                // by its last segment.
                const auto dot = node.typeName.rfind('.');
                for (const auto& name :
                     {node.typeName,
                      dot == std::string::npos ? std::string{} : node.typeName.substr(dot + 1)}) {
                    if (const auto found = layouts.find(name); found != layouts.end()) {
                        into.layouts[name] = found->second;
                    }
                }
                if (const auto found = retags.find(node.typeName); found != retags.end()) {
                    into.retags[node.typeName] = found->second;
                }
            } else if constexpr (std::is_same_v<T, interpreter::VariantValue>) {
                out << "V";
                writeCachedString(out, node.parentType);
                writeCachedString(out, node.tag);
                if (const auto found = modules.find(node.parentType); found != modules.end()) {
                    into.modules[node.parentType] = found->second;
                }
                return list(' ', node.args);
            } else {
                return false;
            }
            return true;
        },
        value->data);
}

auto readStoredValue(std::istream& in, std::uintmax_t fileSize) -> interpreter::ValuePtr {
    auto value = std::make_shared<interpreter::Value>();
    auto count = [&](std::size_t& n) { return static_cast<bool>(in >> n) && in.get() == ' '; };
    auto elements = [&](std::vector<interpreter::ValuePtr>& into) {
        std::size_t n = 0;
        if (!count(n) || n > fileSize) {
            return false;
        }
        for (std::size_t i = 0; i < n; i++) {
            auto element = readStoredValue(in, fileSize);
            if (!element) {
                return false;
            }
            into.push_back(std::move(element));
        }
        return true;
    };
    std::string text;
    switch (in.get()) {
        case 'P': {
            std::size_t index = 0;
            if (!count(index) || !readCachedString(in, fileSize, text)) {
                return nullptr;
            }
            value->data = interpreter::PlaceholderValue{index, text};
            break;
        }
        case 'U': value->data = interpreter::UnitValue{}; break;
        case 'I':
            if (!readCachedString(in, fileSize, text)) {
                return nullptr;
            }
            try {
                value->data = interpreter::IntValue{std::stoll(text)};
            } catch (const std::exception&) {
                return nullptr;
            }
            break;
        case 'N': {
            if (!readCachedString(in, fileSize, text)) {
                return nullptr;
            }
            mpz_class big;
            if (big.set_str(text, 10) != 0) {
                return nullptr;
            }
            value->data = interpreter::BigIntValue{big};
            break;
        }
        case 'F': {
            std::uint64_t bits = 0;
            if (!(in >> bits) || in.get() != ' ') {
                return nullptr;
            }
            double number = 0;
            std::memcpy(&number, &bits, sizeof number);
            value->data = interpreter::FloatValue{number};
            break;
        }
        case 'S': {
            if (!readCachedString(in, fileSize, text)) {
                return nullptr;
            }
            interpreter::StringValue string;
            string.value = std::move(text);
            value->data = std::move(string);
            break;
        }
        case 'C': {
            std::uint32_t code = 0;
            if (!(in >> code) || in.get() != ' ') {
                return nullptr;
            }
            value->data = interpreter::CharValue{static_cast<char32_t>(code)};
            break;
        }
        case 'T': value->data = interpreter::BoolValue{true}; break;
        case 'B': value->data = interpreter::BoolValue{false}; break;
        case 'A':
            if (!readCachedString(in, fileSize, text)) {
                return nullptr;
            }
            value->data = interpreter::AtomValue{std::move(text)};
            break;
        case 'L': {
            std::vector<interpreter::ValuePtr> items;
            if (!elements(items)) {
                return nullptr;
            }
            value->data = interpreter::ListValue{interpreter::ListElements(std::move(items))};
            break;
        }
        case 'X': {
            interpreter::TupleValue tuple;
            if (!elements(tuple.elements)) {
                return nullptr;
            }
            value->data = std::move(tuple);
            break;
        }
        case 'M': {
            interpreter::MapValue map;
            std::size_t n = 0;
            if (!count(n) || n > fileSize) {
                return nullptr;
            }
            for (std::size_t i = 0; i < n; i++) {
                auto key = readStoredValue(in, fileSize);
                auto mapped = key ? readStoredValue(in, fileSize) : nullptr;
                if (!mapped) {
                    return nullptr;
                }
                map.entries.emplace_back(std::move(key), std::move(mapped));
            }
            value->data = std::move(map);
            break;
        }
        case 'R': {
            interpreter::RecordValue record;
            std::size_t n = 0;
            if (!readCachedString(in, fileSize, record.typeName) || !count(n) || n > fileSize) {
                return nullptr;
            }
            for (std::size_t i = 0; i < n; i++) {
                std::string field;
                if (!readCachedString(in, fileSize, field)) {
                    return nullptr;
                }
                auto fieldValue = readStoredValue(in, fileSize);
                if (!fieldValue) {
                    return nullptr;
                }
                record.fields.emplace(std::move(field), std::move(fieldValue));
            }
            value->data = std::move(record);
            break;
        }
        case 'V': {
            interpreter::VariantValue variant;
            if (!readCachedString(in, fileSize, variant.parentType) ||
                !readCachedString(in, fileSize, variant.tag) || in.get() != ' ' ||
                !elements(variant.args)) {
                return nullptr;
            }
            value->data = std::move(variant);
            break;
        }
        default: return nullptr;
    }
    return value;
}

auto storedRoundPath(const std::filesystem::path& root, const std::string& key)
    -> std::filesystem::path {
    return root / "collapse" / key.substr(0, 2) / (key + ".round");
}

// The entry, or nullopt when there is none, it is garbled, or a file it was
// made from has changed since.
auto readStoredRound(const std::filesystem::path& entry) -> std::optional<StoredRound> {
    std::error_code ec;
    const auto fileSize = std::filesystem::file_size(entry, ec);
    if (ec) {
        return std::nullopt;
    }
    std::ifstream in(entry, std::ios::binary);
    std::string header;
    if (!in || !std::getline(in, header) || header != "kex-collapse-round") {
        return std::nullopt;
    }
    StoredRound round;
    std::size_t n = 0;
    if (!(in >> n) || in.get() != ' ' || n > fileSize) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < n; i++) {
        std::string path, stamp;
        if (!readCachedString(in, fileSize, path) || !readCachedString(in, fileSize, stamp)) {
            return std::nullopt;
        }
        if (dependencyStamp(path) != stamp) {
            return std::nullopt;
        }
        round.dependencies.emplace_back(std::move(path), std::move(stamp));
    }
    if (!(in >> n) || in.get() != ' ' || n > fileSize) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < n; i++) {
        std::string type;
        std::size_t fields = 0;
        if (!readCachedString(in, fileSize, type) || !(in >> fields) || in.get() != ' ' ||
            fields > fileSize) {
            return std::nullopt;
        }
        auto& layout = round.layouts[type];
        for (std::size_t f = 0; f < fields; f++) {
            std::string field;
            if (!readCachedString(in, fileSize, field)) {
                return std::nullopt;
            }
            layout.push_back(std::move(field));
        }
    }
    if (!(in >> n) || in.get() != ' ' || n > fileSize) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < n; i++) {
        std::string type, owner;
        if (!readCachedString(in, fileSize, type) || !readCachedString(in, fileSize, owner)) {
            return std::nullopt;
        }
        round.modules.emplace(std::move(type), std::move(owner));
    }
    if (!(in >> n) || in.get() != ' ' || n > fileSize) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < n; i++) {
        std::string type;
        std::size_t fields = 0;
        if (!readCachedString(in, fileSize, type) || !(in >> fields) || in.get() != ' ' ||
            fields > fileSize) {
            return std::nullopt;
        }
        auto& retags = round.retags[type];
        for (std::size_t f = 0; f < fields; f++) {
            std::string field, retag;
            if (!readCachedString(in, fileSize, field) || !readCachedString(in, fileSize, retag)) {
                return std::nullopt;
            }
            retags.emplace(std::move(field), std::move(retag));
        }
    }
    if (!(in >> n) || in.get() != ' ' || n > fileSize) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < n; i++) {
        StoredRound::Outcome outcome;
        const auto kind = in.get();
        if (kind == 'v') {
            if (!readCachedString(in, fileSize, outcome.retag)) {
                return std::nullopt;
            }
            outcome.value = readStoredValue(in, fileSize);
            if (!outcome.value) {
                return std::nullopt;
            }
        } else if (kind != 'w' || !readCachedString(in, fileSize, outcome.why)) {
            return std::nullopt;
        }
        round.outcomes.push_back(std::move(outcome));
    }
    return round;
}

// Written beside the final name and renamed into place, as template scans are.
auto writeStoredRound(const std::filesystem::path& entry, const std::string& body) -> void {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(entry.parent_path(), ec);
    if (ec) {
        return;
    }
    static const auto process = [] {
        std::random_device device;
        return (static_cast<unsigned long long>(device()) << 32) ^ device();
    }();
    static unsigned long long counter = 0;
    auto staging = entry;
    staging += ".tmp." + std::to_string(process) + "." + std::to_string(++counter);
    {
        std::ofstream out(staging, std::ios::binary);
        if (!out) {
            return;
        }
        out << "kex-collapse-round\n" << body;
        if (!out) {
            out.close();
            fs::remove(staging, ec);
            return;
        }
    }
    fs::rename(staging, entry, ec);
    if (ec) {
        fs::remove(staging, ec);
    }
}

// When this process started: a file modified since may have changed after the
// sandbox read it, and its stamp, taken as the round is written, would vouch
// for content the round was not decided from.
const auto processStarted = std::filesystem::file_time_type::clock::now();

// The entry's text for a decided round, or nullopt for one that cannot be
// kept: a value with no literal form, or a dependency changed while building.
auto storedRoundText(
    const std::set<std::string>& dependencies,
    const std::vector<interpreter::ValuePtr>& values,
    const std::vector<std::string>& failures,
    const RecordLayouts& layouts,
    const std::unordered_map<std::string, std::string>& modules,
    const RecordRetags& retags,
    const std::vector<std::string>& valueRetags) -> std::optional<std::string> {
    for (const auto& path : dependencies) {
        std::error_code ec;
        const auto modified = std::filesystem::last_write_time(path, ec);
        if (!ec && modified >= processStarted) {
            return std::nullopt;
        }
    }
    StoredRound round;
    std::ostringstream outcomes;
    outcomes << values.size() << " ";
    for (std::size_t i = 0; i < values.size(); i++) {
        if (values[i]) {
            outcomes << "v";
            writeCachedString(outcomes, i < valueRetags.size() ? valueRetags[i] : std::string{});
            if (!writeStoredValue(outcomes, values[i], layouts, modules, retags, round)) {
                return std::nullopt;
            }
        } else {
            outcomes << "w";
            writeCachedString(outcomes, failures[i]);
        }
    }
    std::ostringstream out;
    out << dependencies.size() << " ";
    for (const auto& path : dependencies) {
        writeCachedString(out, path);
        writeCachedString(out, dependencyStamp(path));
    }
    out << round.layouts.size() << " ";
    for (const auto& [type, fields] : round.layouts) {
        writeCachedString(out, type);
        out << fields.size() << " ";
        for (const auto& field : fields) {
            writeCachedString(out, field);
        }
    }
    out << round.modules.size() << " ";
    for (const auto& [type, owner] : round.modules) {
        writeCachedString(out, type);
        writeCachedString(out, owner);
    }
    out << round.retags.size() << " ";
    for (const auto& [type, fields] : round.retags) {
        writeCachedString(out, type);
        out << fields.size() << " ";
        for (const auto& [field, retag] : fields) {
            writeCachedString(out, field);
            writeCachedString(out, retag);
        }
    }
    out << outcomes.str();
    return out.str();
}

// Where kept rounds live, and the toolchain that decided them: the template
// scans' settings (scanTemplateSource), or none when caching is off.
struct RoundStore {
    std::filesystem::path root;
    std::string toolchainKey;
};

auto roundStore() -> std::optional<RoundStore> {
    const auto& defaults = defaultScanCache();
    const bool own = activeOptions && !activeOptions->scanCache.empty();
    const auto& root = own ? activeOptions->scanCache : defaults.scanCache;
    const auto& toolchain = own ? activeOptions->toolchainKey : defaults.toolchainKey;
    if (root.empty() || toolchain.empty()) {
        return std::nullopt;
    }
    return RoundStore{root, toolchain};
}

// Where the round `key` names is kept.
auto storedRoundEntry(const RoundStore& store, const ExpandOptions& options, const std::string& key)
    -> std::filesystem::path {
    // With the roots: which file a module comes from depends on them, and so
    // does every dependency an entry lists.
    std::string material = "kex-collapse-v1\n" + store.toolchainKey + "\n";
    for (const auto& root : options.moduleRoots) {
        material += root + "\n";
    }
    // And with the build's settings: a value the round reads from
    // Kex.BUILD_ARGS changes with them (kexhq/kex#1059). Each part is
    // length-prefixed, as a value may hold any character.
    for (const auto& [name, value] : kex::buildArgs()) {
        material += "define " + std::to_string(name.size()) + ":" + name +
                    std::to_string(value.size()) + ":" + value + "\n";
    }

    return storedRoundPath(store.root, sha256Hex(material + key));
}

auto addShadows(std::set<std::string>& dependencies, const ExpandOptions& options) -> void {
    const auto roots = effectiveModuleRoots(options.moduleRoots);
    for (auto& path : shadowsOf(dependencies, roots)) {
        dependencies.insert(std::move(path));
    }
}

// The files a program's own items were read from: a dependency merged into
// it is part of what its collapses ran.
auto programFiles(const ast::Program& program) -> std::set<std::string> {
    std::set<std::string> files;
    for (const auto& item : program.items) {
        std::visit(
            [&](const auto& node) {
                if (node && !node->location.file.empty()) {
                    files.insert(std::string(node->location.file));
                }
            },
            item);
    }
    return files;
}

auto canonicalFiles(const std::set<std::string>& files) -> std::set<std::string> {
    std::set<std::string> canonical;
    for (const auto& file : files) {
        std::error_code ec;
        auto path = std::filesystem::weakly_canonical(file, ec).string();
        canonical.insert(ec ? file : std::move(path));
    }
    return canonical;
}

// --- A map bound to a name, read by a builder --------------------------------
//
// `.values({ id: id, role: role })` collapses: the keys are written, and the
// values are runtime names the result carries as placeholders. The same map
// bound first, `let row = { id: id, role: role }` and then `.values(row)`,
// did not — to the collapser `row` is one opaque runtime value, and the
// builder needs its keys. Kex bindings are immutable, so the keys are known:
// each value is bound on its own where `row` was (in order, once, as it
// was evaluated), and a builder that takes `row` is given the map over those
// bindings instead. `row` keeps them, and is dropped when nothing else reads
// it. A name bound again anywhere after it — `let`, `var`, a block's
// parameter, a pattern — is left as it was.

// Is this a call a compiled builder answers?
auto callsBuilder(const ast::Expr& expr, const CompiledNames& compiled) -> bool {
    if (const auto* call = std::get_if<ast::DotCall>(&expr.kind)) {
        std::string owner;
        if (call->receiver && ChainCollapser::qualifierPath(*call->receiver, owner)) {
            return compiled.qualified.count(qualifiedName(owner, call->name)) > 0;
        }
        return compiled.makeFunctions.count(call->name) > 0;
    }
    if (const auto* call = std::get_if<ast::FunctionCall>(&expr.kind)) {
        const auto dot = call->name.rfind('.');
        return dot == std::string::npos
                   ? compiled.functions.count(call->name) > 0
                   : compiled.qualified.count(
                         qualifiedName(call->name.substr(0, dot), call->name.substr(dot + 1))) > 0;
    }
    return false;
}

auto isNamed(const ast::Expr& expr, const std::string& name) -> bool {
    const auto* identifier = std::get_if<ast::Identifier>(&expr.kind);
    return identifier && identifier->name == name;
}

auto spreadMapBindings(std::vector<ast::ExprPtr>& body, const CompiledNames& compiled, int& counter)
    -> void {
    Constants none;
    std::vector<semantic::Diagnostic> unused;
    for (std::size_t i = 0; i < body.size(); i++) {
        auto* let = body[i] ? std::get_if<ast::LetExpr>(&body[i]->kind) : nullptr;
        const auto* bound =
            let && let->pattern ? std::get_if<ast::VarPattern>(&let->pattern->kind) : nullptr;
        auto* map = bound && let->value ? std::get_if<ast::MapExpr>(&let->value->kind) : nullptr;
        if (!map || map->entries.empty() || bound->name == "_") {
            continue;
        }
        bool literalKeys = true;
        for (const auto& entry : map->entries) {
            literalKeys = literalKeys && !entry.spread && entry.key && entry.value &&
                          std::holds_alternative<ast::AtomLiteral>(entry.key->kind);
        }
        if (!literalKeys) {
            continue;
        }
        const auto name = bound->name;

        // What reads it after here: the builder arguments that become the
        // map, and whether anything else does too.
        std::vector<ast::ExprPtr*> givenTo;
        bool readElsewhere = false;
        bool rebound = false;
        Substituter scan{none, unused, {}, {}, {}};
        auto binds = [&](const ast::Pattern& pattern) {
            std::vector<std::string> names;
            scan.patternNames(pattern, names);
            return std::find(names.begin(), names.end(), name) != names.end();
        };
        auto bindsIn = [&](const std::vector<ast::MatchClause>& clauses) {
            for (const auto& clause : clauses) {
                for (const auto& pattern : clause.patterns) {
                    if (pattern && binds(*pattern)) {
                        return true;
                    }
                }
            }
            return false;
        };
        scan.onSlot = [&](ast::ExprPtr& slot) -> bool {
            std::visit(
                [&](auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if constexpr (std::is_same_v<T, ast::Identifier>) {
                        if (node.name == name) {
                            readElsewhere = true;
                        }
                    } else if constexpr (std::is_same_v<T, ast::LetExpr>) {
                        if (node.pattern && binds(*node.pattern)) {
                            rebound = true;
                        }
                    } else if constexpr (std::is_same_v<T, ast::VarExpr>) {
                        if (node.pattern && binds(*node.pattern)) {
                            rebound = true;
                        }
                    } else if constexpr (std::is_same_v<T, ast::AssignExpr>) {
                        if (node.name == name) {
                            rebound = true;
                        }
                    } else if constexpr (std::is_same_v<T, ast::IfExpr>) {
                        if (node.letPattern && binds(*node.letPattern)) {
                            rebound = true;
                        }
                    } else if constexpr (std::is_same_v<T, ast::MatchExpr>) {
                        if (node.subjectBinding == name || bindsIn(node.clauses)) {
                            rebound = true;
                        }
                    } else if constexpr (std::is_same_v<T, ast::ReceiveExpr>) {
                        if (node.senderBinding == name || bindsIn(node.clauses)) {
                            rebound = true;
                        }
                    } else if constexpr (std::is_same_v<T, ast::Lambda>) {
                        for (const auto& param : node.params) {
                            if (param.name == name) {
                                rebound = true;
                            }
                        }
                        if (node.rescue &&
                            (node.rescue->catchAllParam == name || bindsIn(node.rescue->clauses))) {
                            rebound = true;
                        }
                    } else if constexpr (
                        std::is_same_v<T, ast::DotCall> || std::is_same_v<T, ast::FunctionCall>) {
                        if (callsBuilder(*slot, compiled)) {
                            for (auto& arg : node.args) {
                                if (arg && isNamed(*arg, name)) {
                                    givenTo.push_back(&arg);
                                }
                            }
                        }
                    }
                },
                slot->kind);
            return false;
        };
        for (std::size_t j = i + 1; j < body.size() && !rebound; j++) {
            scan.substitute(body[j]);
        }
        if (rebound || givenTo.empty()) {
            continue;
        }
        // Every read of the name that is not one of these arguments.
        std::size_t reads = 0;
        Substituter count{none, unused, {}, {}, {}};
        count.onSlot = [&](ast::ExprPtr& slot) {
            if (isNamed(*slot, name)) {
                reads++;
            }
            return false;
        };
        for (std::size_t j = i + 1; j < body.size(); j++) {
            count.substitute(body[j]);
        }
        readElsewhere = reads > givenTo.size();

        // Each value bound on its own, in order, where the map was.
        const auto where = body[i]->location;
        std::vector<ast::ExprPtr> values;
        const auto id = std::to_string(counter++);
        for (auto& entry : map->entries) {
            const auto& key = std::get<ast::AtomLiteral>(entry.key->kind).name;
            const auto fresh = "__kex_" + name + "_" + key + "_" + id;
            auto pattern = std::make_unique<ast::Pattern>();
            pattern->location = where;
            pattern->kind = ast::VarPattern{fresh};
            auto binding = std::make_unique<ast::Expr>();
            binding->location = entry.value->location;
            binding->kind = ast::LetExpr{std::move(pattern), std::move(entry.value), std::nullopt};
            values.push_back(std::move(binding));
            entry.value = std::make_unique<ast::Expr>();
            entry.value->location = where;
            entry.value->kind = ast::Identifier{fresh};
        }
        for (auto* arg : givenTo) {
            *arg = ast::clone(let->value);
        }
        auto at = body.begin() + static_cast<std::ptrdiff_t>(i);
        if (!readElsewhere) {
            at = body.erase(at);
        }
        const auto added = values.size();
        body.insert(
            at, std::make_move_iterator(values.begin()), std::make_move_iterator(values.end()));
        i += added - (readElsewhere ? 0 : 1);
    }
    // And every block's own body, wherever one sits.
    Substituter blocks{none, unused, {}, {}, {}};
    blocks.onSlot = [&](ast::ExprPtr& slot) {
        // Handed over whole: the call walks the block's own blocks.
        if (auto* lambda = std::get_if<ast::Lambda>(&slot->kind)) {
            spreadMapBindings(lambda->body, compiled, counter);
            return true;
        }
        return false;
    };
    for (auto& expr : body) {
        blocks.substitute(expr);
    }
}

// A check of a program with the modules it uses lent to it (checkedWithModules).
struct WholeCheck {
    // False when a module it uses could not be had: what it declares is unknown.
    bool complete = true;
    // Null when it uses no module: the check without them is the whole check.
    std::unique_ptr<hir::CheckedProgram> checked;
    // The files of the modules lent to it.
    std::vector<std::string> files;
};

auto checkedWithModules(
    ast::Program& program, const hir::CheckedProgram& checked, const ExpandOptions& options)
    -> WholeCheck;

// The retags (RecordRetags) that writing `values` back as literals needs, from
// `checked`; from the whole check, made once into `whole`, when one of them
// holds a record `checked` does not know.
auto retagsFor(
    ast::Program& program,
    const hir::CheckedProgram& checked,
    const std::vector<interpreter::ValuePtr>& values,
    const ExpandOptions& options,
    std::optional<WholeCheck>& whole) -> RecordRetags;

// Whether `checked` reports no error inside `expr`.
auto checksClean(const hir::CheckedProgram& checked, const ast::Expr& expr) -> bool {
    const auto& at = expr.location;
    return std::ranges::none_of(checked.analyzer->diagnostics(), [&](const auto& diagnostic) {
        return diagnostic.level == semantic::Diagnostic::Level::Error &&
               diagnostic.location.file == at.file &&
               diagnostic.location.startOffset >= at.startOffset &&
               diagnostic.location.startOffset < at.endOffset;
    });
}

// Finds every collapsible expression in `program`, evaluates them in one
// sandbox run, and replaces those that produced a reifiable value.
//
// Iterates, because an expression that fails is not the end of the story: a
// chain whose OUTERMOST call needs a runtime value can still have a perfectly
// collapsible interior. Each round records what failed, and the next round's
// walk descends past it. Without this, one unresolvable `.emit()` at the top of
// `compiled_css.kex` cost all seven `.rule` calls underneath it.
//
// Terminates because a round only repeats when the rejected set GREW, and a
// program has finitely many expressions.
auto collapseChains(ast::Program& program, const ExpandOptions& options) -> void {
    auto compiled = compiledNames(program);
    addImportedCompiledNames(program, options, compiled);
    if (compiled.empty()) {
        return;
    }

    int spread = 0;
    walkBodies(
        program.items,
        [&](auto& target) {
            using T = std::decay_t<decltype(target)>;
            if constexpr (std::is_same_v<T, ast::FunctionDef>) {
                for (auto& clause : target.clauses) {
                    spreadMapBindings(clause.body, compiled, spread);
                }
            }
        },
        /*intoCompiled=*/false);

    auto& memo = collapseMemo();
    std::string file;
    if (reuseCollapses()) {
        std::error_code ec;
        file = std::filesystem::weakly_canonical(options.sourcePath, ec).string();
        if (ec || options.sourcePath.empty()) {
            file.clear();
        }
    }
    const bool reuse = !file.empty();
    int round = 0;
    std::unordered_set<const ast::Expr*> rejected;
    // One sandbox for every round: the program it ran in the first is the
    // program the later ones ask about, less the chains that collapsed —
    // and a collapsed chain is the value it stood for. Loading the program
    // again each round was half a second a round for an application's
    // entry file, which takes five. What the sandbox ran stays alive for
    // it: a closure it made may point into a chain since replaced.
    std::vector<ast::ExprPtr> replaced;
    // What the sandbox runs, checked when it starts (it outlives the sandbox).
    std::unique_ptr<hir::CheckedProgram> checked;
    std::unique_ptr<interpreter::Evaluator> evaluator;
    auto replace = [&](ast::ExprPtr& slot, ast::ExprPtr literal) {
        if (evaluator) {
            replaced.push_back(std::move(slot));
        }
        slot = std::move(literal);
    };
    for (;;) {
        ChainCollapser collapser{compiled};
        collapser.rejected = &rejected;
        Constants none;
        // The walk is used purely for its traversal here: onSlot claims every
        // candidate before the constant machinery sees it, so neither the
        // empty constant map nor this sink ever receives anything.
        std::vector<semantic::Diagnostic> unused;
        Substituter walk{none, unused, {}, {}, {}};
        walk.onSlot = [&](ast::ExprPtr& slot) { return collapser.claim(slot); };
        walk.alsoSplit = [&](const std::string& text) {
            for (const auto& name : compiled.functions) {
                if (text.find(name) != std::string::npos) {
                    return true;
                }
            }
            for (const auto& name : compiled.makeFunctions) {
                if (text.find(name) != std::string::npos) {
                    return true;
                }
            }
            for (const auto& identity : compiled.qualified) {
                const auto name = kex::mangle::memberOf(identity);
                if (text.find(name) != std::string::npos) {
                    return true;
                }
            }
            return false;
        };
        walkBodies(
            program.items,
            [&](auto& target) {
                using T = std::decay_t<decltype(target)>;
                if constexpr (std::is_same_v<T, ast::FunctionDef>) {
                    walk.functionBody(target);
                } else {
                    walk.substitute(target);
                }
            },
            /*intoCompiled=*/false);
        if (collapser.candidates.empty()) {
            return;
        }

        // Decided already, by an earlier expansion of the same file?
        const auto key =
            reuse ? collapseRoundKey(file, round++, collapser.candidates) : std::string{};
        const auto known = reuse ? memo.find(key) : memo.end();
        if (known != memo.end()) {
            noteDependencies(known->second.dependencies);
            bool grew = false;
            for (std::size_t i = 0; i < collapser.candidates.size(); i++) {
                const auto& candidate = collapser.candidates[i];
                const auto& outcome = known->second.outcomes[i];
                const SourceLocation where = (*candidate.slot)->location;
                if (outcome.literal) {
                    replace(*candidate.slot, ast::clone(outcome.literal));
                    if (options.report) {
                        options.report->push_back({where, true, {}});
                    }
                    continue;
                }
                if (options.report) {
                    options.report->push_back({where, false, outcome.why});
                }
                grew = rejected.insert(candidate.slot->get()).second || grew;
            }
            if (!grew) {
                return;
            }
            continue;
        }

        // Or by an earlier build, from files as they still are?
        const auto store = reuse ? roundStore() : std::nullopt;
        std::filesystem::path entry;
        if (store) {
            entry = storedRoundEntry(*store, options, key);
        }
        if (auto kept = store ? readStoredRound(entry) : std::nullopt;
            kept && kept->outcomes.size() == collapser.candidates.size()) {
            // Reified first, every one: a value that no longer reifies
            // leaves the round to be evaluated after all.
            std::vector<ast::ExprPtr> literals(collapser.candidates.size());
            bool usable = true;
            for (std::size_t i = 0; usable && i < literals.size(); i++) {
                const auto& candidate = collapser.candidates[i];
                if (!kept->outcomes[i].value) {
                    continue;
                }
                std::string why;
                literals[i] = valueToLiteral(
                    kept->outcomes[i].value, (*candidate.slot)->location, why,
                    {&kept->layouts, &candidate.exprs, &kept->modules, &kept->retags},
                    kept->outcomes[i].retag);
                usable = literals[i] != nullptr;
            }
            if (usable) {
                MemoRound remembered;
                for (const auto& [path, _] : kept->dependencies) {
                    remembered.dependencies.insert(path);
                }
                noteDependencies(remembered.dependencies);
                bool grew = false;
                for (std::size_t i = 0; i < collapser.candidates.size(); i++) {
                    const auto& candidate = collapser.candidates[i];
                    const SourceLocation where = (*candidate.slot)->location;
                    if (literals[i]) {
                        remembered.outcomes.push_back({ast::clone(literals[i]), {}});
                        replace(*candidate.slot, std::move(literals[i]));
                        if (options.report) {
                            options.report->push_back({where, true, {}});
                        }
                        continue;
                    }
                    remembered.outcomes.push_back({nullptr, kept->outcomes[i].why});
                    if (options.report) {
                        options.report->push_back({where, false, kept->outcomes[i].why});
                    }
                    grew = rejected.insert(candidate.slot->get()).second || grew;
                }
                memo.emplace(key, std::move(remembered));
                if (!grew) {
                    return;
                }
                continue;
            }
        }

        std::vector<interpreter::Evaluator::ExpressionRequest> requests;
        requests.reserve(collapser.candidates.size());
        for (const auto& candidate : collapser.candidates) {
            requests.push_back({candidate.slot->get(), candidate.names});
        }

        std::vector<interpreter::ValuePtr> values;
        std::vector<std::string> reasons;
        RecordLayouts layouts;
        std::unordered_map<std::string, std::string> typeModules;
        RecordRetags retags;
        // The check that knows the modules the program uses, made once a round
        // needs it.
        std::optional<WholeCheck> whole;
        try {
            SandboxClock clock;
            if (!evaluator) {
                evaluator = std::make_unique<interpreter::Evaluator>(options.interfaces);
                useModuleRoots(*evaluator, options);
                evaluator->loadPrelude();
                if (options.interfaces) {
                    checked = hir::checkCompileTime(program, options.interfaces);
                    evaluator->setProgram(&*checked->program);
                }
                clock.started();
                values = evaluator->evaluateExpressions(
                    program, requests, options.timeout,
                    options.report || reuse ? &reasons : nullptr);
            } else {
                values = evaluator->evaluateMoreExpressions(
                    requests, options.timeout, options.report || reuse ? &reasons : nullptr);
            }
            layouts = evaluator->recordFieldOrder();
            typeModules = evaluator->typeModules();
            if (checked) {
                retags = retagsFor(program, *checked, values, options, whole);
            }
        } catch (const std::exception&) {
            // Collapse is an optimization: if the sandbox itself cannot run,
            // the program still compiles and builds its values at runtime.
            return;
        }

        std::vector<CollapseOutcome> decided;
        // What an entry keeps: the value of each candidate that became a
        // literal, and why each other one did not.
        std::vector<interpreter::ValuePtr> keptValues;
        std::vector<std::string> keptWhy;
        std::vector<std::string> keptRetags;
        bool grew = false;
        for (std::size_t i = 0; i < collapser.candidates.size() && i < values.size(); i++) {
            const auto& candidate = collapser.candidates[i];
            const auto* claimed = candidate.slot->get();
            std::string why;
            // The candidate's own type, as the checker found it, says where
            // the value holds a distinct type.
            const auto retag = checked ? retagCode(
                                             checked->program->typeOf(**candidate.slot),
                                             checked->analyzer->checker())
                                       : std::string{};
            // Reify into a separate expression first: a placeholder the
            // reifier cannot resolve fails partway, and overwriting the slot
            // before knowing that would leave a half-built literal.
            const SourceLocation where = (*candidate.slot)->location;
            std::size_t retagsWritten = 0;
            auto literal =
                values[i] ? valueToLiteral(
                                values[i], where, why,
                                {&layouts, &candidate.exprs, &typeModules, &retags, &retagsWritten},
                                retag)
                          : nullptr;
            // A literal that says which distinct types it holds says what the
            // value holds, not what was written: `profile: "u1"` reads back
            // as `profile: "u1".as(UserId)` either way. Collapsed only when
            // what was written checks, or the check would never see its error.
            if (literal && retagsWritten > 0) {
                if (!whole) {
                    whole = checkedWithModules(program, *checked, options);
                }
                const auto* by = whole->checked ? whole->checked.get() : checked.get();
                if (!whole->complete || !checksClean(*by, **candidate.slot)) {
                    literal = nullptr;
                    why = "what is written does not check";
                }
            }
            if (literal) {
                replace(*candidate.slot, std::move(literal));
                if (reuse) {
                    decided.push_back({ast::clone(*candidate.slot), {}});
                }
                if (reuse) {
                    keptValues.push_back(values[i]);
                    keptWhy.emplace_back();
                    keptRetags.push_back(retag);
                }
                if (options.report) {
                    options.report->push_back({where, true, {}});
                }
                continue;
            }
            // `why` is set when reification failed; otherwise the reason came
            // from evaluation.
            if (why.empty() && i < reasons.size()) {
                why = reasons[i];
            }
            if (why.empty()) {
                why = "it could not be evaluated";
            }
            if (reuse) {
                decided.push_back({nullptr, why});
            }
            if (reuse) {
                keptValues.push_back(nullptr);
                keptWhy.push_back(why);
                keptRetags.emplace_back();
            }
            if (options.report) {
                options.report->push_back({where, false, std::move(why)});
            }
            grew = rejected.insert(claimed).second || grew;
        }
        // Only a round every candidate of which was decided.
        if (reuse && decided.size() == collapser.candidates.size()) {
            MemoRound remembered{std::move(decided), {}};
            if (const auto* recorder = DependencyRecorder::current()) {
                remembered.dependencies = recorder->files();
            }
            std::set<std::string> own = programFiles(program);
            for (const auto& candidate : collapser.candidates) {
                own.insert(std::string((*candidate.slot)->location.file));
            }
            own.insert(options.sourcePath);
            own.erase(std::string{});
            for (auto& path : canonicalFiles(own)) {
                remembered.dependencies.insert(std::move(path));
            }
            addShadows(remembered.dependencies, options);
            if (store) {
                if (const auto text = storedRoundText(
                        remembered.dependencies, keptValues, keptWhy, layouts, typeModules, retags,
                        keptRetags)) {
                    writeStoredRound(entry, *text);
                }
            }
            memo.emplace(key, std::move(remembered));
        }
        if (!grew) {
            return;
        }
    }
}

// --- Constants across modules ----------------------------------------------
//
// A `compiled do` constant is known while compiling, so it is known to every
// module that refers to it, not only to the one that declares it: there it
// is substituted as the literal it is, exactly as in its own module. Its
// declaring module still drops it from the emitted code, and nothing is left
// to call at runtime — what reads `DB.Schema.Users` reads the table itself,
// written into the program. A builder chain over such a value is then known
// all the way through, and collapses.

// What a `using` of one module brings in by bare name: the constants of its
// `compiled` blocks, and everything else public.
struct ModuleNames {
    std::unordered_set<std::string> constants;
    std::unordered_set<std::string> others;
};

// What a module's `compiled do` blocks evaluated, by the module that owns
// each constant, with the record layouts that writing them as literals needs.
struct ModuleExports {
    ScopedConstants constants;
    RecordLayouts layouts;
    std::unordered_map<std::string, std::string> modules;
    RecordRetags retags;
    // Every module the file declares, constants or not.
    std::unordered_set<std::string> declared;
    // What a `using` of each brings in.
    std::unordered_map<std::string, ModuleNames> names;
    // The files these were made from (DependencyRecorder), repeated to
    // whoever is answered from this entry instead of reading them.
    std::set<std::string> dependencies;
};

// The expansion that `exportsOf` is running, and where its constants go. Only
// the expansion of that very file writes here: the sandbox expands every
// module it loads, through this same function, and those are not asked.
struct ExportSink {
    std::string path;
    ModuleExports* into;
};
thread_local ExportSink* exportSink = nullptr;

// Whether a parsed file declares any compile-time constant at all — most do
// not, and those need no expansion to say so.
auto declaresConstants(const ast::Program& program) -> bool {
    bool found = false;
    auto scan = [&](auto&& self, const auto& items) -> void {
        for (const auto& item : items) {
            if (const auto* block = std::get_if<std::unique_ptr<ast::CompiledBlock>>(&item)) {
                if (!*block) {
                    continue;
                }
                for (const auto& entry : (*block)->items) {
                    if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&entry)) {
                        if (*fn && ast::isValueBinding(**fn)) {
                            found = true;
                        }
                    }
                }
            } else if (const auto* mod = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item)) {
                if (*mod) {
                    self(self, (*mod)->body);
                }
            }
        }
    };
    scan(scan, program.items);
    return found;
}

// The names of every module a parsed file declares, nested ones included.
auto declaredModules(const ast::Program& program) -> std::unordered_set<std::string> {
    std::unordered_set<std::string> names;
    auto scan = [&](auto&& self, const auto& items) -> void {
        for (const auto& item : items) {
            if (const auto* mod = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item)) {
                if (*mod) {
                    names.insert((*mod)->name);
                    self(self, (*mod)->body);
                }
            }
        }
    };
    scan(scan, program.items);
    return names;
}

// The names one declaration takes in the scope it is written in: a function's,
// or a type's with its constructors'.
template <typename Node>
auto declaredBy(const Node& node, std::unordered_set<std::string>& names) -> void {
    if constexpr (std::is_same_v<Node, ast::FunctionDef> || std::is_same_v<Node, ast::RecordDef>) {
        names.insert(node.name);
    } else if constexpr (std::is_same_v<Node, ast::TypeDef>) {
        names.insert(node.name);
        if (!node.variants || isTransparentTypeAlias(node) || isTypeUnion(node)) {
            return;
        }
        for (const auto& variant : *node.variants) {
            if (!variant) {
                continue;
            }
            if (const auto* plain = std::get_if<ast::TypeName>(&variant->kind)) {
                names.insert(plain->dotted());
            } else if (const auto* applied = std::get_if<ast::GenericType>(&variant->kind)) {
                names.insert(applied->name.dotted());
            }
        }
    }
}

// Those of each module of a parsed file, by module.
auto moduleNames(const ast::Program& program) -> std::unordered_map<std::string, ModuleNames> {
    std::unordered_map<std::string, ModuleNames> names;
    auto scan = [&](auto&& self, const auto& items, const std::string& module,
                    bool compiled) -> void {
        for (const auto& item : items) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(*node)>;
                    if (!node) {
                        return;
                    }
                    if constexpr (std::is_same_v<T, ast::ModuleDef>) {
                        self(self, node->body, node->name, false);
                    } else if constexpr (std::is_same_v<T, ast::VisibilityBlock>) {
                        if (node->isPublic) {
                            self(self, node->items, module, false);
                        }
                    } else if constexpr (std::is_same_v<T, ast::CompiledBlock>) {
                        self(self, node->items, module, true);
                    } else if constexpr (std::is_same_v<T, ast::FunctionDef>) {
                        auto& into = names[module];
                        (compiled && ast::isValueBinding(*node) ? into.constants : into.others)
                            .insert(node->name);
                    } else {
                        declaredBy(*node, names[module].others);
                    }
                },
                item);
        }
    };
    scan(scan, program.items, "", false);
    return names;
}

// Whether a file could declare a `compiled` block at all: most modules a
// program uses do not, and need no parse to say so.
auto mentionsCompiled(const std::string& path) -> bool {
    static ReadFiles<bool> seen;
    noteDependency(path);
    if (const auto* found = seen.find(path)) {
        return *found;
    }
    auto stamp = fileStamp(path);
    std::ifstream input(path);
    std::stringstream source;
    source << input.rdbuf();
    return seen.keep(path, std::move(stamp), source.str().find("compiled") != std::string::npos);
}

// The names the items of one scope declare, which come before any a `using`
// brings in.
template <typename Items>
auto namesDeclaredIn(const Items& items, std::unordered_set<std::string>& names) -> void {
    for (const auto& item : items) {
        std::visit(
            [&](const auto& node) {
                using T = std::decay_t<decltype(*node)>;
                if (!node) {
                    return;
                }
                if constexpr (
                    std::is_same_v<T, ast::VisibilityBlock> ||
                    std::is_same_v<T, ast::CompiledBlock>) {
                    namesDeclaredIn(node->items, names);
                } else {
                    declaredBy(*node, names);
                }
            },
            item);
    }
}

// The names the `using`s in reach bring in, by the rules a plain name is
// imported by: a declaration of the scope's own comes first, then one an
// `only:` lists, then a whole module's. One that two modules bring in alike is
// ambiguous where it is written.
struct UsingReach {
    struct Import {
        BareNames::Constant constant;
        std::string module;
        bool isConstant = false;
        bool isExplicit = false;
    };
    std::map<std::string, Import> imports;
    std::unordered_set<std::string> declared;

    auto declare(const std::unordered_set<std::string>& names) -> void {
        declared.insert(names.begin(), names.end());
        std::erase_if(imports, [&](const auto& import) { return names.contains(import.first); });
    }

    auto offer(const std::string& name, Import import) -> void {
        if (declared.contains(name)) {
            return;
        }
        const auto [found, added] = imports.try_emplace(name, import);
        auto& standing = found->second;
        if (added || standing.module == import.module ||
            (standing.isExplicit && !import.isExplicit)) {
            return;
        }
        if (import.isExplicit && !standing.isExplicit) {
            standing = std::move(import);
        } else if (standing.isConstant || import.isConstant) {
            standing.isConstant = true;
            standing.constant = {{}, {}, standing.module, import.module};
        }
    }

    auto names() const -> BareNames {
        BareNames bare;
        for (const auto& [name, import] : imports) {
            // Anything else is the checker's to resolve.
            if (import.isConstant) {
                bare.constants.emplace(name, import.constant);
            }
        }
        return bare;
    }
};

// The constants a module's file declares, evaluated: by expanding a fresh
// parse of it, once per file. Null for a file already being expanded for its
// constants further up — modules that refer to each other's constants in a
// cycle cannot both be first, and the one asked second sees none.
auto exportsOf(const std::string& path, const ExpandOptions& options) -> const ModuleExports* {
    static ReadFiles<ModuleExports> seen;
    static std::unordered_set<std::string> underway;
    noteDependency(path);
    if (const auto* found = seen.find(path)) {
        noteDependencies(found->dependencies);
        return found;
    }
    if (!underway.insert(path).second) {
        return nullptr;
    }
    auto stamp = fileStamp(path);
    ModuleExports exports;
    std::optional<DependencyRecorder> recorder;
    if (recordingDependencies()) {
        recorder.emplace();
        noteDependency(path);
    }
    auto* previous = exportSink;
    try {
        std::ifstream input(path);
        std::stringstream source;
        source << input.rdbuf();
        Lexer lexer(source.str(), path);
        Parser parser(lexer.tokenizeAll(), path);
        auto program = parser.parseProgram();
        exports.declared = declaredModules(program);
        exports.names = moduleNames(program);
        if (parser.diagnostics().empty() && declaresConstants(program)) {
            ExpandOptions inner;
            inner.sourcePath = path;
            inner.moduleRoots = options.moduleRoots;
            inner.timeout = options.timeout;
            inner.scanCache = options.scanCache;
            inner.toolchainKey = options.toolchainKey;
            inner.interfaces = options.interfaces;
            ExportSink sink{path, &exports};
            exportSink = &sink;
            std::vector<semantic::Diagnostic> ignored;
            (void)expand(program, ignored, inner);
        }
    } catch (const std::exception&) {}
    exportSink = previous;
    underway.erase(path);
    if (recorder) {
        exports.dependencies = recorder->files();
    }
    const auto dependencies = exports.dependencies;
    return &seen.keep(path, std::move(stamp), std::move(exports), dependencies);
}

// Another module's file, parsed and expanded to be checked with.
struct ModuleSource {
    std::shared_ptr<const std::string> path; // what the program's locations name
    std::shared_ptr<const ast::Program> program;
    // The modules it names, through `using` or a qualified reference, in order.
    // Checking the module says which, so it is asked once for all the files
    // that use it.
    std::vector<std::string> names;
};

// The modules `program` names, as `analyzer` found them, in one order every
// time.
auto modulesNamedBy(const ast::Program& program, const semantic::Analyzer& analyzer)
    -> std::vector<std::string> {
    auto names = module::collectUsingModules(program);
    names.insert(
        names.end(), analyzer.referencedModules().begin(), analyzer.referencedModules().end());
    std::ranges::sort(names);
    return names;
}

// Null where it cannot be had: a file that does not parse or expand, which is
// reported where that file is built, or one being expanded further up.
auto moduleSourceOf(const std::string& path, const ExpandOptions& options) -> const ModuleSource* {
    static ReadFiles<ModuleSource> seen;
    static std::unordered_set<std::string> underway;
    if (const auto* found = seen.find(path)) {
        return found->program ? found : nullptr;
    }
    if (!underway.insert(path).second) {
        return nullptr;
    }
    auto stamp = fileStamp(path);
    ModuleSource source{std::make_shared<const std::string>(path), nullptr, {}};
    // Its files are its own expansion's to read, not the asking one's.
    DependencyRecorder recorder;
    // Nor are its constants anyone's exports.
    auto* previous = std::exchange(exportSink, nullptr);
    try {
        std::ifstream input(path);
        std::stringstream text;
        text << input.rdbuf();
        Lexer lexer(text.str(), *source.path);
        Parser parser(lexer.tokenizeAll(), *source.path);
        auto program = std::make_shared<ast::Program>(parser.parseProgram());
        auto inner = options;
        inner.sourcePath = path;
        inner.report = nullptr;
        std::vector<semantic::Diagnostic> ignored;
        if (parser.diagnostics().empty() && expand(*program, ignored, inner)) {
            semantic::Analyzer analysis(options.interfaces);
            (void)analysis.analyze(*program);
            source.names = modulesNamedBy(*program, analysis);
            source.program = std::move(program);
        }
    } catch (const std::exception&) {}
    exportSink = previous;
    underway.erase(path);
    const auto& kept = seen.keep(path, std::move(stamp), std::move(source), recorder.files());
    return kept.program ? &kept : nullptr;
}

// `program` checked with the modules it uses lent to it, and those they use.
// `checked` is the check without them.
auto checkedWithModules(
    ast::Program& program, const hir::CheckedProgram& checked, const ExpandOptions& options)
    -> WholeCheck {
    const module::Resolver resolver(effectiveModuleRoots(options.moduleRoots));
    const auto canonical = [](const std::string& path) {
        return std::filesystem::weakly_canonical(path).string();
    };
    std::unordered_set<std::string> loaded{canonical(options.sourcePath)};
    for (const auto& companion : program.companionFiles) {
        loaded.insert(canonical(companion));
    }
    std::vector<ast::TopLevelItem> modules;
    std::vector<std::string> files;
    bool complete = true;
    const auto load = [&](auto&& self, const std::vector<std::string>& names) -> void {
        for (const auto& name : names) {
            if (semantic::isAutomaticImport(options.interfaces, name)) {
                continue;
            }
            const auto resolved = resolver.resolve(name);
            if (!resolved || !loaded.insert(canonical(resolved->path)).second) {
                continue;
            }
            // A module of the standard library is checked with the compiler:
            // its interface says all that is asked of it.
            if (options.interfaces->modules.contains(resolved->moduleName) &&
                isStandardLibrarySource(resolved->path)) {
                continue;
            }
            files.push_back(resolved->path);
            const auto* source = moduleSourceOf(resolved->path, options);
            auto copy = source ? ast::clone(*source->program) : std::nullopt;
            if (!copy) {
                complete = false;
                return;
            }
            self(self, source->names);
            for (auto& item : copy->items) {
                if (ast::isMergedDeclaration(item)) {
                    modules.push_back(std::move(item));
                }
            }
        }
    };
    load(load, modulesNamedBy(program, *checked.analyzer));
    if (!complete) {
        return {false, nullptr, {}};
    }
    if (modules.empty()) {
        return {};
    }
    return {
        true, hir::checkCompileTime(program, options.interfaces, std::move(modules)),
        std::move(files)};
}

// The errors in the constants of `program` once the modules it uses are known,
// and those they use. `checked` is the check without them. None when a module
// cannot be had: what it declares would be reported as undefined.
auto errorsWithModules(
    ast::Program& program, const hir::CheckedProgram& checked, const ExpandOptions& options)
    -> std::vector<semantic::Diagnostic> {
    const auto whole = checkedWithModules(program, checked, options);
    if (!whole.complete) {
        return {};
    }
    return whole.checked ? whole.checked->constantErrors : checked.constantErrors;
}

// Collects the identity of each record in `value`.
auto collectRecords(const interpreter::ValuePtr& value, std::unordered_set<std::string>& into)
    -> void {
    if (!value) {
        return;
    }
    const auto all = [&](const auto& parts) {
        for (const auto& part : parts) {
            collectRecords(part, into);
        }
    };
    std::visit(
        [&](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, interpreter::RecordValue>) {
                into.insert(node.typeName);
                for (const auto& [name, field] : node.fields) {
                    collectRecords(field, into);
                }
            } else if constexpr (
                std::is_same_v<T, interpreter::ListValue> ||
                std::is_same_v<T, interpreter::TupleValue>) {
                all(node.elements);
            } else if constexpr (std::is_same_v<T, interpreter::VariantValue>) {
                all(node.args);
            } else if constexpr (std::is_same_v<T, interpreter::MapValue>) {
                for (const auto& [key, held] : node.entries) {
                    collectRecords(key, into);
                    collectRecords(held, into);
                }
            }
        },
        value->data);
}

// The records of the modules one whole check had, with their retags. A
// record's fields are the same for every file that builds one, so the next
// file asks here: checking all the modules again for each took most of the
// time Slick was built in.
struct ModuleRecords {
    std::vector<std::string> roots;
    const semantic::ImportedInterfaces* interfaces = nullptr;
    std::map<std::string, std::string> stamps;
    std::unordered_set<std::string> records;
    RecordRetags retags;
};

auto keptModuleRecords() -> std::vector<ModuleRecords>& {
    static std::vector<ModuleRecords> kept;
    return kept;
}

auto retagsFor(
    ast::Program& program,
    const hir::CheckedProgram& checked,
    const std::vector<interpreter::ValuePtr>& values,
    const ExpandOptions& options,
    std::optional<WholeCheck>& whole) -> RecordRetags {
    const auto& checker = checked.analyzer->checker();
    const auto recordsOf = [](const semantic::TypeChecker& of) {
        std::unordered_set<std::string> records;
        of.forEachRecordField([&](const std::string& record, const std::string&,
                                  const semantic::TypePtr&) { records.insert(record); });
        return records;
    };
    const auto known = recordsOf(checker);
    std::unordered_set<std::string> built;
    for (const auto& value : values) {
        collectRecords(value, built);
    }
    const auto unknown = [&](const std::string& record) { return !known.contains(record); };
    if (std::ranges::none_of(built, unknown)) {
        return recordRetags(checker);
    }
    const auto roots = effectiveModuleRoots(options.moduleRoots);
    auto& kept = keptModuleRecords();
    if (!whole) {
        std::erase_if(kept, [](const ModuleRecords& modules) {
            return std::ranges::any_of(modules.stamps, [](const auto& stamp) {
                return fileStamp(stamp.first) != stamp.second;
            });
        });
        // A record of the program's own may have a field of a type only the
        // modules know, so it takes the whole check.
        const auto found = std::ranges::find_if(kept, [&](const ModuleRecords& modules) {
            return modules.interfaces == options.interfaces && modules.roots == roots &&
                   std::ranges::all_of(built, [&](const std::string& record) {
                       return unknown(record) ? modules.records.contains(record)
                                              : !checker.declaresRecord(record);
                   });
        });
        if (found != kept.end()) {
            auto retags = recordRetags(checker);
            for (const auto& [record, fields] : found->retags) {
                retags.try_emplace(record, fields);
            }
            return retags;
        }
        whole = checkedWithModules(program, checked, options);
    }
    if (!whole->checked) {
        return recordRetags(checker);
    }
    const auto& everything = whole->checked->analyzer->checker();
    auto retags = recordRetags(everything);
    ModuleRecords modules{roots, options.interfaces, {}, {}, {}};
    for (const auto& file : whole->files) {
        modules.stamps.emplace(file, fileStamp(file));
    }
    for (auto& record : recordsOf(everything)) {
        if (unknown(record)) {
            if (const auto fields = retags.find(record); fields != retags.end()) {
                modules.retags.insert(*fields);
            }
            modules.records.insert(record);
        }
    }
    kept.push_back(std::move(modules));
    return retags;
}

// Substitutes, in `program`, every reference to another module's compile-time
// constant with its literal: `DB.Schema.Users`, `Config.LIMIT`, and `A.X` under
// `using M, as: A`. Before anything else is evaluated, so that the program's
// own constants and chains may be made of them. Every qualified name the
// program mentions is a candidate owner; one that is no module, or a module
// that declares no constants, costs a lookup and a parse, once.
auto importConstants(
    ast::Program& program,
    const ExpandOptions& options,
    std::vector<semantic::Diagnostic>& diagnostics) -> bool {
    auto roots = effectiveModuleRoots(options.moduleRoots);
    const module::Resolver resolver(roots);

    // Fully qualified owners are the same everywhere. Aliases are lexical:
    // two modules may both call their own, different dependency `Config`.
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> owners;
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> aliases;
    // The `using`s that bring names in, by the scope they are written in.
    std::unordered_map<std::string, std::vector<ast::UsingBlock*>> usings;
    auto scanUsings = [&](auto&& self, auto& items, const std::string& scope) -> void {
        for (auto& item : items) {
            if (auto* use = std::get_if<std::unique_ptr<ast::UsingBlock>>(&item)) {
                if (!*use) {
                    continue;
                }
                std::string name = (*use)->module.dotted();
                if ((*use)->alias) {
                    aliases[scope][*(*use)->alias] = name;
                }
                if (semantic::resolve_core::usingImportsNames((*use)->alias, (*use)->onlyNames)) {
                    usings[scope].push_back(use->get());
                }
            } else if (auto* mod = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item)) {
                if (*mod) {
                    self(self, (*mod)->body, (*mod)->name);
                }
            }
        }
    };
    scanUsings(scanUsings, program.items, "");
    const auto ownModules = declaredModules(program);
    const auto ownNames = moduleNames(program);
    // The module of this file `named` names from `scope`, or null.
    const auto ownModule = [&](const std::string& named, const std::string& scope) {
        const auto path = semantic::resolve_core::resolveModulePathIn(
            scope, named,
            [&](const std::string& candidate) { return ownModules.contains(candidate); });
        return ownModules.contains(path) ? std::optional(path) : std::nullopt;
    };
    // Whether the module `named` names from `scope` could declare a constant.
    const auto couldDeclare = [&](const std::string& named, const std::string& scope) {
        if (const auto own = ownModule(named, scope)) {
            const auto declared = ownNames.find(*own);
            return declared != ownNames.end() && !declared->second.constants.empty();
        }
        const auto resolved = resolver.resolve(named, scope);
        return resolved && mentionsCompiled(resolved->path);
    };
    bool bareConstants = false;
    for (const auto& [scope, uses] : usings) {
        for (const auto* use : uses) {
            bareConstants = bareConstants || couldDeclare(use->module.dotted(), scope);
        }
    }
    {
        Constants none;
        std::vector<semantic::Diagnostic> unused;
        Substituter finder{none, unused, {}, {}, {}};
        std::string currentScope;
        finder.onSlot = [&](ast::ExprPtr& slot) {
            const auto* call = std::get_if<ast::DotCall>(&slot->kind);
            std::string owner;
            if (call && call->receiver && call->args.empty() && call->namedArgs.empty() &&
                !call->block && finder.qualifierPath(*call->receiver, owner)) {
                owners[currentScope].emplace(owner, owner);
            }
            return false;
        };
        finder.onUsing = [&](ast::UsingExpr& use) -> BareNames {
            const auto named = use.module.dotted();
            if (use.alias) {
                aliases[currentScope].emplace(*use.alias, named);
            }
            bareConstants = bareConstants || couldDeclare(named, currentScope);
            return {};
        };
        auto scanOwners = [&](auto&& self, auto& items, const std::string& scope) -> void {
            currentScope = scope;
            walkScopeBodies(items, [&](auto& target) { finder.scopeBody(target); });
            for (auto& item : items) {
                if (auto* mod = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item)) {
                    if (*mod) {
                        self(self, (*mod)->body, (*mod)->name);
                    }
                }
            }
        };
        scanOwners(scanOwners, program.items, "");
    }

    ScopedConstants imported;
    std::unordered_map<std::string, ScopedConstants> scopedImports;
    RecordLayouts layouts;
    std::unordered_map<std::string, std::string> modules;
    RecordRetags retags;
    // What the file of the module `named` names from `scope` declares, with
    // that module's full name; null for this file itself.
    const auto moduleAt =
        [&](const std::string& named,
            const std::string& scope) -> std::pair<const ModuleExports*, std::string> {
        auto resolved = resolver.resolve(named, scope);
        if (!resolved) {
            return {};
        }
        const auto self = [&](const module::Resolution& found) {
            return std::filesystem::weakly_canonical(found.path) ==
                   std::filesystem::weakly_canonical(options.sourcePath);
        };
        // The relative candidate did not pan out when the file it matched
        // does not declare that module — the container heuristic accepts
        // `mid.kex` for a nested `Mid.Leaf` it need not define. Then `Leaf`
        // written inside `module Mid` means the top-level `Leaf`, as it does
        // to lsp::Workspace::ensureModule.
        const auto declares = [&](const module::Resolution& found) {
            if (self(found)) {
                return ownModules.contains(found.moduleName);
            }
            const auto* exports = exportsOf(found.path, options);
            return exports && exports->declared.contains(found.moduleName);
        };
        if (resolved->moduleName != named && !declares(*resolved)) {
            if (auto plain = resolver.resolve(named, "")) {
                resolved = std::move(plain);
            }
        }
        if (self(*resolved)) {
            return {};
        }
        const auto* exports = exportsOf(resolved->path, options);
        if (!exports) {
            return {};
        }
        return {exports, resolved->moduleName};
    };
    // Writing one of its constants as a literal needs its records' layouts.
    const auto useLayouts = [&](const ModuleExports& exports) {
        for (const auto& [record, fields] : exports.layouts) {
            layouts.emplace(record, fields);
        }
        for (const auto& [type, owner] : exports.modules) {
            modules.emplace(type, owner);
        }
        for (const auto& [record, fields] : exports.retags) {
            retags.emplace(record, fields);
        }
    };
    auto gather = [&](const std::string& written, const std::string& named,
                      const std::string& scope, ScopedConstants& destination) -> void {
        const auto [exports, module] = moduleAt(named, scope);
        if (!exports) {
            return;
        }
        const auto theirs = exports->constants.find(module);
        if (theirs == exports->constants.end() || theirs->second.empty()) {
            return;
        }
        destination[written] = theirs->second;
        useLayouts(*exports);
    };
    // Adds what one `using` brings in.
    const auto addUsing = [&](UsingReach& reach, auto& use, const std::string& scope) -> void {
        if (!bareConstants ||
            !semantic::resolve_core::usingImportsNames(use.alias, use.onlyNames)) {
            return;
        }
        const auto offer = [&](const std::string& module, const ModuleNames& names,
                               const auto& constantOf) {
            const auto selected = [&](const std::string& name) {
                return semantic::resolve_core::usingSelectsName(
                    name, use.onlyNames, use.exceptNames);
            };
            const bool isExplicit = !use.onlyNames.empty();
            for (const auto& name : names.constants) {
                if (selected(name)) {
                    reach.offer(name, {constantOf(name), module, true, isExplicit});
                }
            }
            for (const auto& name : names.others) {
                if (selected(name)) {
                    reach.offer(name, {{}, module, false, isExplicit});
                }
            }
            for (const auto& name : use.onlyNames) {
                if (names.constants.contains(name)) {
                    use.inlinedNames.push_back(name);
                }
            }
        };
        const auto written = use.module.dotted();
        if (const auto own = ownModule(written, scope)) {
            if (const auto names = ownNames.find(*own); names != ownNames.end()) {
                std::vector<std::string> path;
                for (auto at = *own; !at.empty(); at = kex::mangle::scopeOf(at)) {
                    path.insert(path.begin(), kex::mangle::memberOf(at));
                }
                offer(*own, names->second, [&](const std::string&) {
                    return BareNames::Constant{{}, path, {}, {}};
                });
            }
            return;
        }
        const auto [exports, module] = moduleAt(written, scope);
        if (!exports) {
            return;
        }
        const auto names = exports->names.find(module);
        if (names == exports->names.end()) {
            return;
        }
        useLayouts(*exports);
        const auto values = exports->constants.find(module);
        offer(module, names->second, [&, exports = exports](const std::string& name) {
            BareNames::Constant constant;
            if (values != exports->constants.end()) {
                if (const auto value = values->second.find(name); value != values->second.end()) {
                    constant.value = value->second;
                }
            }
            return constant;
        });
    };
    for (const auto& [scope, names] : owners) {
        for (const auto& [written, named] : names) {
            gather(written, named, scope, scopedImports[scope]);
        }
    }
    for (const auto& [scope, names] : aliases) {
        for (const auto& [written, named] : names) {
            gather(written, named, scope, scopedImports[scope]);
        }
    }
    if (imported.empty() && scopedImports.empty() && !bareConstants) {
        return true;
    }

    bool ok = true;
    std::unordered_set<std::string> reported;
    auto substituteScope = [&](auto&& self, auto& items, const std::string& scope,
                               ScopedConstants visible, UsingReach reach) -> void {
        std::unordered_set<std::string> declared;
        namesDeclaredIn(items, declared);
        reach.declare(declared);
        if (const auto here = usings.find(scope); here != usings.end()) {
            for (auto* use : here->second) {
                addUsing(reach, *use, scope);
            }
        }
        if (auto local = scopedImports.find(scope); local != scopedImports.end()) {
            for (const auto& [name, values] : local->second) {
                visible[name] = values;
            }
        }
        Constants none;
        Substituter substituter{none, diagnostics, {}, {},
                                {},   {},          {}, {&layouts, nullptr, &modules, &retags}};
        substituter.scoped = &visible;
        substituter.opened.push_back(reach.names());
        std::vector<UsingReach> local{reach};
        substituter.namesModule = [&](const std::string& name) {
            for (auto from = scope;; from = kex::mangle::scopeOf(from)) {
                if (const auto here = aliases.find(from);
                    here != aliases.end() && here->second.contains(name)) {
                    return true;
                }
                if (from.empty()) {
                    break;
                }
            }
            return ownModule(name, scope) || resolver.resolve(name, scope).has_value();
        };
        substituter.onUsing = [&](ast::UsingExpr& use) {
            // Those already open are the ones around this one.
            local.resize(substituter.opened.size());
            auto inner = local.back();
            addUsing(inner, use, scope);
            local.push_back(inner);
            return inner.names();
        };
        walkScopeBodies(
            items, [&](auto& target) { substituter.scopeBody(target); },
            [&](const ast::MakeDef& make, const auto& walk) {
                std::unordered_set<std::string> own;
                namesDeclaredIn(make.body, own);
                substituter.inScope({own.begin(), own.end()}, walk);
            });
        ok = ok && !substituter.isAmbiguous;
        for (const auto& reference : substituter.remaining) {
            if (!reported.insert(qualifiedName(scope, reference)).second) {
                continue;
            }
            ReifyFailure why;
            if (kex::mangle::hasScope(reference)) {
                if (const auto found = visible.find(kex::mangle::scopeOf(reference));
                    found != visible.end()) {
                    if (const auto value = found->second.find(kex::mangle::memberOf(reference));
                        value != found->second.end()) {
                        (void)valueToLiteral(
                            value->second, SourceLocation{}, why,
                            {&layouts, nullptr, &modules, &retags});
                    }
                }
            } else if (const auto found = reach.imports.find(reference);
                       found != reach.imports.end() && found->second.constant.value) {
                (void)valueToLiteral(
                    found->second.constant.value, SourceLocation{}, why,
                    {&layouts, nullptr, &modules, &retags});
            }
            addNotInlinable(diagnostics, reference, std::move(why));
            ok = false;
        }
        for (auto& item : items) {
            if (auto* mod = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item)) {
                if (*mod) {
                    self(self, (*mod)->body, (*mod)->name, visible, reach);
                }
            }
        }
    };
    substituteScope(substituteScope, program.items, "", imported, {});
    return ok;
}
} // namespace

auto expand(
    ast::Program& program,
    std::vector<semantic::Diagnostic>& diagnostics,
    const ExpandOptions& options) -> bool {
    // Template scans read their cache settings from here (scanTemplateSource).
    struct ActiveOptions {
        const ExpandOptions* previous;
        explicit ActiveOptions(const ExpandOptions& options) : previous(activeOptions) {
            activeOptions = &options;
        }
        ~ActiveOptions() {
            activeOptions = previous;
        }
    } active{options};
    // A module of the program's own under a stdlib module's name is its own
    // from here on, in every mode: each of the program's files passes here
    // right after it is parsed. Before the compile-time sandbox runs any of
    // it, which would otherwise reach the stdlib's module.
    module::shadowStandardLibraryModules(program, options.sourcePath, options.moduleRoots);
    // What this file's collapses are made from, for keeping them (collapseChains).
    std::optional<DependencyRecorder> recorder;
    if (reuseCollapses()) {
        recorder.emplace();
        noteDependency(options.sourcePath);
    }
    // --- 0. Fold Kex.embed(...) and Template.text/.html(...) everywhere.
    // Unconditional: a program using either has no `compiled do` block at
    // all, so both must run before the hasBlock check below would otherwise
    // skip the rest of this function. Embeds first, since
    // `Template.text(Kex.embed(...))` needs the embed already folded to a
    // literal before the template call's own argument-shape check runs.
    // A function whose embed path names its own parameter becomes one clause
    // per matching file first, so each clause has a literal path to fold.
    // Looking for those files reads the disk too: where embedding is refused,
    // the fold below reports the call.
    if (options.mayEmbed && !expandEmbedDispatch(program, options.sourcePath, diagnostics)) {
        return false;
    }
    int templateCounter = 0;
    if (!foldEmbeds(program, options, diagnostics)) {
        return false;
    }
    if (!foldTemplates(program, diagnostics, options, templateCounter)) {
        return false;
    }

    // --- 0b. Other modules' constants, as literals: before this file's own
    // are evaluated, since those may be made of them.
    if (!importConstants(program, options, diagnostics)) {
        return false;
    }

    // --- 1. Find the constants, in source order.
    std::vector<std::string> names;
    std::vector<SourceLocation> locations;
    bool hasBlock = false;
    auto scan = [&](auto&& self, auto& items, const std::string& scope) -> void {
        for (auto& item : items) {
            if (auto* mod = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item)) {
                if (*mod) {
                    self(self, (*mod)->body, (*mod)->name);
                }
                continue;
            }
            auto* block = std::get_if<std::unique_ptr<ast::CompiledBlock>>(&item);
            if (!block || !*block) {
                continue;
            }
            hasBlock = true;
            for (auto& entry : (*block)->items) {
                if (auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&entry)) {
                    if (*fn && ast::isValueBinding(**fn)) {
                        names.push_back(qualifiedName(scope, (*fn)->name));
                        locations.push_back((*fn)->location);
                    }
                }
            }
        }
    };
    scan(scan, program.items, "");
    // A file with no block of its own still calls the builders of the modules
    // it uses: that is most of them, an application's every file.
    if (!hasBlock) {
        collapseChains(program, options);
        return true;
    }

    // Which scope does each generation template belong to? A `let %name(...)`
    // inside `module M do compiled do ... end end` must produce a function OF M,
    // not a top-level function. The template pointer identifies its block, so
    // map it to the owning module before anything runs. Null means top level.
    std::unordered_map<const void*, ast::ModuleDef*> templateOwner;
    {
        auto record = [&](auto&& self, auto& items, ast::ModuleDef* owner) -> void {
            for (auto& item : items) {
                if (auto* mod = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item)) {
                    if (*mod) {
                        self(self, (*mod)->body, mod->get());
                    }
                    continue;
                }
                auto* block = std::get_if<std::unique_ptr<ast::CompiledBlock>>(&item);
                if (!block || !*block) {
                    continue;
                }
                for (auto& entry : (*block)->items) {
                    auto* expr = std::get_if<ast::ExprPtr>(&entry);
                    if (!expr || !*expr) {
                        continue;
                    }
                    Constants none;
                    Substituter finder{none, diagnostics, {}, {}, {}};
                    finder.onGenerated = [&](const ast::GeneratedDecl& decl) {
                        templateOwner[templateId(decl.function)] = owner;
                    };
                    finder.substitute(*expr);
                }
                // Generation effects may live in an ordinary compiled helper
                // function (`let emit(name) do record %name ... end`). Find
                // those templates too, or records emitted by a helper inside
                // a module would incorrectly be appended at top level.
                Constants none;
                Substituter finder{none, diagnostics, {}, {}, {}};
                finder.onGenerated = [&](const ast::GeneratedDecl& decl) {
                    templateOwner[templateId(decl.function)] = owner;
                };
                walkBodies((*block)->items, [&](auto& target) {
                    using T = std::decay_t<decltype(target)>;
                    if constexpr (std::is_same_v<T, ast::FunctionDef>) {
                        finder.functionBody(target);
                    } else {
                        finder.substitute(target);
                    }
                });
            }
        };
        record(record, program.items, nullptr);
    }

    // --- 2. Run the block once, against the whole program.
    //
    // This both forces the constants AND executes any generation code: a
    // driver loop is ordinary compile-time code, and `let %name(...)` records
    // a declaration as it runs (Evaluator's GeneratedDecl case). That is why
    // `each`, `eachIndexed`, nesting and conditionals need no support here —
    // they are just code the sandbox runs.
    ScopedConstants constants;
    std::vector<interpreter::Evaluator::GeneratedDeclaration> generated;
    // Declared field order for every record the sandbox knows, the prelude's
    // included — a reified record has to be written in its declared order,
    // which on BEAM is its tuple layout.
    RecordLayouts layouts;
    std::unordered_map<std::string, std::string> typeModules;
    // Where the fields of each record hold a distinct type (RecordRetags).
    RecordRetags retags;
    // Evaluated already, by an earlier build from files as they still are? A
    // block that generates declarations is run each time: they are made from
    // its own nodes.
    const auto store = reuseCollapses() && !options.sourcePath.empty() && templateOwner.empty()
                           ? roundStore()
                           : std::nullopt;
    std::filesystem::path entry;
    std::optional<StoredRound> kept;
    if (store) {
        const auto own = *canonicalFiles({options.sourcePath}).begin();
        entry = storedRoundEntry(*store, options, "constants " + own);
        kept = readStoredRound(entry);
        if (kept && kept->outcomes.size() != names.size()) {
            kept.reset();
        }
    }
    const auto define = [&](std::size_t i, const interpreter::ValuePtr& value) {
        constants[kex::mangle::scopeOf(names[i])].emplace(kex::mangle::memberOf(names[i]), value);
    };
    if (kept) {
        for (const auto& [path, _] : kept->dependencies) {
            noteDependency(path);
        }
        layouts = std::move(kept->layouts);
        typeModules = std::move(kept->modules);
        retags = std::move(kept->retags);
        for (std::size_t i = 0; i < names.size(); i++) {
            if (kept->outcomes[i].value) {
                define(i, kept->outcomes[i].value);
            }
        }
    } else {
        // Checked first, so the sandbox reads the checker's answers.
        const auto checked =
            options.interfaces ? hir::checkCompileTime(program, options.interfaces) : nullptr;
        if (checked && !checked->constantErrors.empty()) {
            // Some may only be names of modules not known here.
            auto errors = errorsWithModules(program, *checked, options);
            if (!errors.empty()) {
                std::ranges::move(errors, std::back_inserter(diagnostics));
                return false;
            }
        }
        const SourceLocation blame = locations.empty() ? SourceLocation{} : locations.front();
        std::vector<interpreter::ValuePtr> values;
        try {
            SandboxClock clock;
            interpreter::Evaluator evaluator(options.interfaces);
            useModuleRoots(evaluator, options);
            evaluator.loadPrelude();
            if (checked) {
                evaluator.setProgram(&*checked->program);
            }
            clock.started();
            values = evaluator.evaluateConstants(program, names, options.timeout);
            generated = evaluator.generatedDeclarations();
            layouts = evaluator.recordFieldOrder();
            typeModules = evaluator.typeModules();
            if (checked) {
                std::optional<WholeCheck> whole;
                retags = retagsFor(program, *checked, values, options, whole);
            }
        } catch (const interpreter::EvaluationTimeout&) {
            addError(
                diagnostics, blame, diag::Code::CompileTimeEvaluationTimedOut,
                {{"ms", std::to_string(options.timeout.count())}});
            return false;
        } catch (const interpreter::CompileTimeEffect& effect) {
            addError(
                diagnostics, effect.where().value_or(blame), diag::Code::CompileTimeEffect,
                {{"call", effect.call()}});
            return false;
        } catch (const interpreter::ConstantFailure& failure) {
            addError(
                diagnostics, failure.where(), diag::Code::ConstantTryFailed,
                {{"name", failure.name()}, {"error", failure.error()}});
            return false;
        } catch (const std::exception& crash) {
            addError(
                diagnostics, blame, diag::Code::CompileTimeEvaluationFailed,
                {{"error", crash.what()}});
            return false;
        }
        for (std::size_t i = 0; i < names.size() && i < values.size(); i++) {
            if (values[i]) {
                define(i, values[i]);
            }
        }
        if (store && generated.empty() && values.size() == names.size()) {
            std::set<std::string> dependencies;
            if (const auto* reading = DependencyRecorder::current()) {
                dependencies = reading->files();
            }
            for (auto& path : canonicalFiles({options.sourcePath})) {
                dependencies.insert(std::move(path));
            }
            addShadows(dependencies, options);
            if (const auto text = storedRoundText(
                    dependencies, values, std::vector<std::string>(values.size()), layouts,
                    typeModules, retags, {})) {
                writeStoredRound(entry, *text);
            }
        }
    }
    if (exportSink && exportSink->path == options.sourcePath) {
        exportSink->into->constants = constants;
        exportSink->into->layouts = layouts;
        exportSink->into->modules = typeModules;
        exportSink->into->retags = retags;
    }

    // --- 3. Substitute every use with the computed literal.
    std::unordered_set<std::string> keep;
    bool ok = true;
    std::unordered_set<std::string> reportedFailures;
    // `outer` is the module of each constant in reach around this scope. What
    // the scope declares itself comes before those.
    using ConstantOwners = std::unordered_map<std::string, std::string>;
    auto substituteScope = [&](auto&& self, auto& items, const std::string& scope,
                               ConstantOwners inReach) -> void {
        std::unordered_set<std::string> declared;
        namesDeclaredIn(items, declared);
        std::erase_if(
            inReach, [&](const auto& constant) { return declared.contains(constant.first); });
        for (const auto& [name, value] : constants[scope]) {
            inReach[name] = scope;
        }
        Constants visible;
        for (const auto& [name, owner] : inReach) {
            visible[name] = constants[owner].at(name);
        }
        Substituter substituter{
            visible, diagnostics, {}, {}, {}, {}, {}, {&layouts, nullptr, &typeModules, &retags}};
        substituter.scoped = &constants;
        substituter.scope = scope;
        walkScopeBodies(items, [&](auto& target) { substituter.scopeBody(target); });
        for (const auto& reference : substituter.remaining) {
            const auto name = kex::mangle::memberOf(reference);
            const auto owner = kex::mangle::hasScope(reference) ? kex::mangle::scopeOf(reference)
                                                                : inReach.at(name);
            const auto identity = qualifiedName(owner, name);
            keep.insert(identity);
            if (!reportedFailures.insert(identity).second) {
                continue;
            }
            ReifyFailure why;
            (void)valueToLiteral(constants[owner].at(name), SourceLocation{}, why, {&layouts});
            addNotInlinable(diagnostics, identity, std::move(why));
            ok = false;
        }
        for (auto& item : items) {
            if (auto* mod = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item)) {
                if (*mod) {
                    self(self, (*mod)->body, (*mod)->name, inReach);
                }
            }
        }
    };
    substituteScope(substituteScope, program.items, "", {});

    // --- 3b. Instantiate the generated declarations.
    //
    // Each recorded `let %name(...)` becomes a real FunctionDef: the template
    // is CLONED (one template, N independent bodies), given its resolved name,
    // and has the compile-time bindings it closed over baked in as literals —
    // a loop variable does not exist at runtime, so it cannot survive as a
    // reference. Parameters of the generated function shadow those bindings,
    // which falls out of Substituter skipping any name it does not know.
    // Each entry is appended to the scope that declared its template.
    for (const auto& decl : generated) {
        if (decl.name.empty()) {
            addError(diagnostics, decl.location, diag::Code::GeneratedDeclarationEmptyName);
            ok = false;
            continue;
        }
        // A generated name has to be a legal identifier of the right KIND:
        // types are upper-case, functions lower-case. Without this a
        // `type %{name}` over lower-case data silently declared a type called
        // `small`, which nothing can ever reference.
        {
            // A `make`'s name is its TARGET TYPE, so it wants upper-case for
            // the same reason a `type` does.
            const bool wantsUpper =
                std::holds_alternative<std::shared_ptr<ast::TypeDef>>(decl.function) ||
                std::holds_alternative<std::shared_ptr<ast::RecordDef>>(decl.function) ||
                std::holds_alternative<std::shared_ptr<ast::MakeDef>>(decl.function);
            const unsigned char lead = static_cast<unsigned char>(decl.name.front());
            const bool isUpper = lead >= 'A' && lead <= 'Z';
            const bool isLower = (lead >= 'a' && lead <= 'z') || lead == '_';
            if (wantsUpper && !isUpper) {
                const bool make =
                    std::holds_alternative<std::shared_ptr<ast::MakeDef>>(decl.function);
                const bool record =
                    std::holds_alternative<std::shared_ptr<ast::RecordDef>>(decl.function);
                if (isLower) {
                    addError(
                        diagnostics, decl.location,
                        make     ? diag::Code::GeneratedMakeTargetNotUpperTry
                        : record ? diag::Code::GeneratedRecordNameNotUpperTry
                                 : diag::Code::GeneratedTypeNameNotUpperTry,
                        {{"name", decl.name}, {"fix", "%{name.capitalize}"}});
                } else {
                    addError(
                        diagnostics, decl.location,
                        make     ? diag::Code::GeneratedMakeTargetNotUpper
                        : record ? diag::Code::GeneratedRecordNameNotUpper
                                 : diag::Code::GeneratedTypeNameNotUpper,
                        {{"name", decl.name}});
                }
                ok = false;
                continue;
            }
            if (!wantsUpper && !isLower) {
                addError(
                    diagnostics, decl.location, diag::Code::GeneratedFunctionNameNotLower,
                    {{"name", decl.name}});
                ok = false;
                continue;
            }
        }
        auto owner = templateOwner.find(templateId(decl.function));
        auto* into = owner != templateOwner.end() ? owner->second : nullptr;

        if (auto* fnTemplate = std::get_if<std::shared_ptr<ast::FunctionDef>>(&decl.function)) {
            if (!*fnTemplate) {
                continue;
            }
            auto copy = ast::clone(**fnTemplate);
            copy->name = decl.name;
            copy->location = decl.location;
            spliceTypes(*copy, decl.typeSplices, diagnostics, ok);
            // A parameter of the generated function must win over a same-named
            // compile-time binding, so drop those from the substitution map.
            Constants captured;
            for (const auto& [bound, value] : decl.bindings) {
                captured.emplace(bound, value);
            }
            for (const auto& clause : copy->clauses) {
                for (const auto& param : clause.params) {
                    if (param.name) {
                        captured.erase(*param.name);
                    }
                }
            }
            Substituter inner{captured, diagnostics, {}, {}, {}, {}, {}, {&layouts}};
            inner.functionBody(*copy);
            if (into) {
                into->body.push_back(std::move(copy));
            } else {
                program.items.push_back(std::move(copy));
            }
            continue;
        }

        if (auto* makeTemplate = std::get_if<std::shared_ptr<ast::MakeDef>>(&decl.function)) {
            if (!*makeTemplate) {
                continue;
            }
            auto copy = ast::clone(**makeTemplate);
            copy->location = decl.location;
            // The template's target is null — the name was not known when it
            // was parsed. Build it now from the resolved name.
            copy->target = std::make_unique<ast::TypeExpr>();
            copy->target->location = decl.location;
            copy->target->kind = ast::TypeName{{decl.name}};
            // Same hygiene as a generated function, applied to every function:
            // the loop variables the bodies closed over do not exist at
            // runtime, so they are baked in as literals. Each function's own
            // parameters shadow them.
            Constants captured;
            for (const auto& [bound, value] : decl.bindings) {
                captured.emplace(bound, value);
            }
            // Replace the driver loops with the functions they declared, then
            // apply hygiene to every function the block now has.
            spliceNestedFunctions(*copy, decl, diagnostics, ok);
            Substituter scope{captured, diagnostics, {}, {}, {}, {}, {}, {&layouts}};
            substituteMakeBodies(*copy, scope, captured);
            if (into) {
                into->body.push_back(std::move(copy));
            } else {
                program.items.push_back(std::move(copy));
            }
            continue;
        }

        if (auto* typeTemplate = std::get_if<std::shared_ptr<ast::TypeDef>>(&decl.function)) {
            if (!*typeTemplate) {
                continue;
            }
            auto copy = ast::clone(**typeTemplate);
            copy->name = decl.name;
            copy->location = decl.location;
            // A generated type's body is types, not expressions, so there is
            // nothing for the hygiene substitution to do here.
            if (into) {
                into->body.push_back(std::move(copy));
            } else {
                program.items.push_back(std::move(copy));
            }
            continue;
        }

        if (auto* recordTemplate = std::get_if<std::shared_ptr<ast::RecordDef>>(&decl.function)) {
            if (!*recordTemplate) {
                continue;
            }
            auto copy = ast::clone(**recordTemplate);
            copy->name = decl.name;
            copy->location = decl.location;
            Constants captured;
            for (const auto& [bound, value] : decl.bindings) {
                captured.emplace(bound, value);
            }
            Substituter scope{captured, diagnostics, {}, {}, {}, {}, {}, {&layouts}};
            for (auto& field : copy->fields) {
                if (field.defaultValue) {
                    scope.substitute(*field.defaultValue);
                }
            }
            if (into) {
                into->body.push_back(std::move(copy));
            } else {
                program.items.push_back(std::move(copy));
            }
        }
    }

    // GeneratedDecl is a compile-time EFFECT. Helpers that contain one are
    // still ordinary functions and may be hoisted out of `compiled`, so every
    // executed effect must become Unit before semantic analysis and lowering.
    // Leaving the node behind makes the BEAM path fail with "unimplemented
    // expr node GeneratedDecl" even though its record was emitted correctly.
    {
        Constants none;
        Substituter eraser{none, diagnostics, {}, {}, {}};
        eraser.onSlot = [](ast::ExprPtr& slot) {
            if (!slot || !std::holds_alternative<ast::GeneratedDecl>(slot->kind)) {
                return false;
            }
            slot->kind = ast::TupleExpr{{}};
            return true;
        };
        walkBodies(program.items, [&](auto& target) {
            using T = std::decay_t<decltype(target)>;
            if constexpr (std::is_same_v<T, ast::FunctionDef>) {
                eraser.functionBody(target);
            } else {
                eraser.substitute(target);
            }
        });
    }

    // A generated body may embed a file its loop variable names
    // (`Kex.embed("views/${name}.ket")`): step 0 never saw it, since a
    // template is only a declaration until the loop runs. Now that the
    // bindings are literals, fold those embeds and templates too.
    if (ok && !generated.empty()) {
        ok = foldEmbeds(program, options, diagnostics) &&
             foldTemplates(program, diagnostics, options, templateCounter);
    }

    // --- 4. Collapse compiled-builder chains that are already fully known.
    //
    // After substitution, so the constants are already literals and "mentions a
    // lower-case name" is an exact test for "depends on something that only
    // exists at runtime" — but BEFORE the hoist below, which removes the
    // `compiled` blocks that tell collapse which functions are its own. Getting
    // that order wrong disables the feature silently: `compiledNames` returns
    // an empty set and every chain is left alone.
    if (ok) {
        collapseChains(program, options);
    }

    // --- 5. Drop the definitions. A constant is gone from the emitted module
    // entirely — no nullary function, nothing exported. Only constants whose
    // uses were all substituted are removed; anything left referenced keeps
    // its definition so the program still resolves.
    // Every surviving declaration is HOISTED into the enclosing scope and the
    // block itself removed, so no `CompiledBlock` reaches anything downstream.
    //
    // Two things fall out of that, both of which used to be bugs:
    //  - The type checker walks past a `CompiledBlock`, so declarations inside
    //    one were never checked. Hoisted, they are ordinary declarations and
    //    are checked like any other.
    //  - Top-level lowering has no `CompiledBlock` case, so a block holding a
    //    `make` outside any module died with "unimplemented top-level item".
    //    There is no longer a block to lower.
    auto prune = [&](auto&& self, auto& items, const std::string& scope) -> void {
        using Item = std::decay_t<decltype(items[0])>;
        std::vector<Item> hoisted;
        for (std::size_t i = 0; i < items.size();) {
            if (auto* mod = std::get_if<std::unique_ptr<ast::ModuleDef>>(&items[i])) {
                if (*mod) {
                    self(self, (*mod)->body, (*mod)->name);
                }
                i++;
                continue;
            }
            auto* block = std::get_if<std::unique_ptr<ast::CompiledBlock>>(&items[i]);
            if (!block || !*block) {
                i++;
                continue;
            }
            for (auto& entry : (*block)->items) {
                auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&entry);
                const bool inlined = fn && *fn && ast::isValueBinding(**fn) &&
                                     constants[scope].count((*fn)->name) &&
                                     !keep.count(qualifiedName(scope, (*fn)->name));
                // A bare expression in a compiled block is compile-time work
                // and nothing else — a driver loop, typically. It has already
                // run, and its generated declarations are now real items, so
                // keeping it would re-run the loop at runtime.
                if (inlined || std::holds_alternative<ast::ExprPtr>(entry)) {
                    continue;
                }
                std::visit(
                    [&](auto& held) {
                        using Held = std::decay_t<decltype(held)>;
                        if constexpr (!std::is_same_v<Held, ast::ExprPtr>) {
                            hoisted.push_back(std::move(held));
                        }
                    },
                    entry);
            }
            items.erase(items.begin() + static_cast<long>(i));
        }
        for (auto& item : hoisted) {
            items.push_back(std::move(item));
        }
    };
    prune(prune, program.items, "");

    // Generated declarations (`let %{name}(...)`) arrive one per `let`, so
    // fold them into functions the way the parser folded the written ones.
    ast::groupFunctionClauses(program);
    return ok;
}

auto fileStamp(const std::string& path) -> std::string {
    return dependencyStamp(path);
}

auto shadowsOf(const std::set<std::string>& files, const std::vector<std::string>& roots)
    -> std::set<std::string> {
    namespace fs = std::filesystem;
    std::vector<fs::path> canonicalRoots;
    for (const auto& root : roots) {
        std::error_code ec;
        canonicalRoots.push_back(fs::weakly_canonical(root, ec));
    }
    std::set<std::string> shadows;
    for (const auto& file : files) {
        const fs::path path{file};
        if (path.extension() != ".kex") {
            continue;
        }
        for (const auto& root : canonicalRoots) {
            const auto relative = path.lexically_relative(root);
            if (relative.empty() || *relative.begin() == "..") {
                continue;
            }
            for (const auto& other : canonicalRoots) {
                shadows.insert((other / relative).lexically_normal().string());
                for (auto parent = relative.parent_path(); !parent.empty();
                     parent = parent.parent_path()) {
                    shadows.insert(
                        (other / parent).lexically_normal().replace_extension(".kex").string());
                }
            }
        }
    }
    return shadows;
}

} // namespace kex::compiled
