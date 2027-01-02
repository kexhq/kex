#pragma once

#include "../ast/ast.hxx"
#include "../common/diagnostic_codes.hxx"
#include "name_index.hxx"
#include "backend_table.hxx"
#include "module_info.hxx"
#include "typechecker.hxx"
#include <algorithm>
#include <functional>
#include <optional>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

namespace kex::semantic {

struct DiagnosticNote {
    SourceLocation location;
    std::string message;
};

// A secondary span of a diagnostic (kexhq/kex#657): a place the problem
// involves besides the one it is reported at, such as the annotation an
// expected type came from. Printed underlined with `-` beside the primary
// span's `^`, its message beneath.
struct DiagnosticLabel {
    SourceLocation location;
    std::string message;
};

struct Diagnostic {
    enum class Level { Error, Warning };
    Level level;
    SourceLocation location;
    std::string message;
    // Exclusive end position for ranged diagnostics. Point diagnostics leave
    // this empty, preserving the existing line/column behavior.
    std::optional<SourceLocation> endLocation = std::nullopt;
    std::vector<DiagnosticNote> notes;
    // The kind of problem (kexhq/kex#656), and the values its template was
    // filled with: `message` is the English rendering of the two, kept so a
    // translation can render them again.
    diag::Code code = diag::Code::None;
    diag::Args args = {};
    // What the primary span is, printed beside its `^` ("this is a String");
    // empty prints none. The secondary spans, each with its own message.
    std::string label = {};
    std::vector<DiagnosticLabel> labels = {};
};

inline auto hasErrors(const std::vector<Diagnostic>& diagnostics) -> bool {
    return std::ranges::any_of(
        diagnostics, [](const Diagnostic& each) { return each.level == Diagnostic::Level::Error; });
}

// A check that failed, thrown where the caller reports problems as an
// exception (the REPL). what() is the first message; the diagnostics keep
// their codes.
struct DiagnosticError : std::runtime_error {
    explicit DiagnosticError(Diagnostic diagnostic)
        : DiagnosticError(std::vector<Diagnostic>{std::move(diagnostic)}) {}
    explicit DiagnosticError(std::vector<Diagnostic> all)
        : std::runtime_error(all.empty() ? std::string{} : all.front().message),
          diagnostics(std::move(all)) {}
    std::vector<Diagnostic> diagnostics;
};

// A diagnostic of a registered kind, its message rendered from the template.
inline auto makeDiagnostic(
    Diagnostic::Level level, diag::Code code, SourceLocation location, diag::Args args = {})
    -> Diagnostic {
    auto message = diag::render(code, args);
    return Diagnostic{
        .level = level,
        .location = location,
        .message = std::move(message),
        .code = code,
        .args = std::move(args),
    };
}

class Analyzer {
public:
    explicit Analyzer(const ImportedInterfaces* importedInterfaces = nullptr)
        : m_checker(importedInterfaces), m_importedInterfaces(importedInterfaces) {}
    // The interfaces it checks against (the prelude's, usually), or null.
    auto importedInterfaces() const -> const ImportedInterfaces* {
        return m_importedInterfaces;
    }
    // The checker whose answers the analysis holds, read directly rather than
    // through a forward per answer.
    auto checker() const -> const TypeChecker& {
        return m_checker;
    }
    // What completion may offer after `receiver` at `at` (TypeChecker::
    // memberCompletions): probes the checker, so not const.
    auto memberCompletions(const TypePtr& receiver, const ast::Expr& at)
        -> std::vector<TypeChecker::MemberCompletion> {
        return m_checker.memberCompletions(receiver, at);
    }
    // The arms a `match` still owes (TypeChecker::owedArms): reads the
    // checker's sum types and union members, so not const.
    auto owedArms(const ast::MatchExpr& node, const TypePtr& subject)
        -> std::vector<TypeChecker::OwedArm> {
        return m_checker.owedArms(node, subject);
    }
    // What completion may offer for a bare name at `at` (TypeChecker::
    // bareCompletions).
    auto bareCompletions(const ast::Expr& at) -> std::vector<std::string> {
        return m_checker.bareCompletions(at);
    }

    // The program's own files, the entry first (then a spec's base), as
    // opposed to the dependencies merged into it: a `using` of a module
    // nothing describes is warned of there.
    auto setEntryFiles(std::vector<std::string> files) -> void {
        m_entryFiles = std::move(files);
    }
    // The backends the program is checked for (#856): a call in the entry
    // files that cannot work on one of them, and is not guarded by
    // `X.module.supports?(:f)`, is warned of. None: no such warning.
    auto setTargetBackends(std::vector<const BackendTable*> targets) -> void {
        m_targetBackends = std::move(targets);
    }
    // A call of the program's own code to a function that cannot work on
    // `table`'s backend (#856): what `kex --features` lists, and, when not
    // guarded, what the warning names. `function` is the callee as written
    // qualified (`Net.Socket.TLS.connect`, `BEAM.lists.reverse`).
    struct UnsupportedCall {
        SourceLocation location;
        std::string caller;
        std::string module;
        std::string name;
        std::string backend;
        std::string cause;
        std::string reason;
        bool guarded = false;
        bool interop = false;
        // It answers a Result, examined where it is made (a `match`, a
        // `let`, `.error?`): Error(UnsupportedBackend) is handled there.
        bool handled = false;
    };
    auto unsupportedCalls(const ast::Program& program, const BackendTable& table) const
        -> std::vector<UnsupportedCall>;
    // Whether such a `using` is an error (a build) or a warning (an editor,
    // where a dependency may not be fetched yet).
    auto setMissingModuleIsError(bool error) -> void {
        m_missingModuleIsError = error;
    }
    // Keeps what tooling reads of the names (nameIndex), for the entry file.
    // A build does not ask.
    auto setIndexesNames(bool indexes) -> void {
        m_checker.setRecordsNames(indexes);
        m_indexesNames = indexes;
    }
    // The program's symbols, the references to them and the names in scope
    // at each point of the entry file, from the checker's record of them
    // (empty unless setIndexesNames).
    auto nameIndex() const -> const NameIndex& {
        return m_nameIndex;
    }
    // Where the build finds a module outside the program and its interfaces
    // (its source roots), for the rule that an exported module must exist.
    auto setModuleLocator(
        std::function<bool(const std::string& module, const std::string& current)> locate) -> void {
        m_moduleLocator = std::move(locate);
    }
    // The backend modules this build links, which lowering finds providers
    // in: a call one of them alone answers is resolved to its dispatcher.
    // Unset (the REPL, the prelude build), no such call is resolved.
    auto setLinkedModules(std::set<std::string> modules) -> void {
        m_checker.linkModules(std::move(modules));
    }
    auto analyze(const ast::Program& program) -> bool;
    // Whether analyze() ran: an Analyzer only set up (a `--no-check` build)
    // has decided nothing.
    auto analyzed() const -> bool {
        return m_analyzed;
    }
    auto diagnostics() const -> const std::vector<Diagnostic>&;

    // Presentation-widened `typeOf` — see TypeChecker::displayTypeOf.
    auto displayTypeOf(const ast::Expr* expr) const -> TypePtr;
    // A binding's type, widened alike — see TypeChecker::displayBindingTypeOf.
    auto displayBindingTypeOf(const ast::Pattern& pattern) const -> TypePtr;
    // A shown type as text, as a hover and the REPL write it: what inference left
    // undetermined written `?` (or a letter, when it recurs), names as this
    // program reads them. None when nothing is known.
    auto displayTypeText(const TypePtr& type) const -> std::optional<std::string>;
    auto typeMap() const -> const std::unordered_map<const ast::Expr*, TypePtr>&;
    auto assignmentTargetTypeOf(const ast::Expr* expr) const -> TypePtr;
    // Why a function needs a capability: the callee that carried the
    // requirement in, or none when the function reaches it itself.
    struct CapabilityReason {
        std::string via;                          // the callee's name, "" when direct
        const ast::FunctionDef* viaDef = nullptr; // the callee, when this program's
    };
    // Capabilities `def` needs, each with why. Nothing is annotated, so this
    // is the only place a reader can learn what a function needs: tooling
    // displays it (kexhq/kex#143). Computed from the checker's decisions
    // (computeCapabilityRequirements), so a `make` function, a call with a
    // receiver and an overload are each the function the call reaches.
    auto requiredCapabilities(const ast::FunctionDef& def) const
        -> const std::map<std::string, CapabilityReason>* {
        auto found = m_requiredCapabilities.find(&def);
        return found == m_requiredCapabilities.end() || found->second.empty() ? nullptr
                                                                              : &found->second;
    }
    // What a caller of `def` needs: its requirements, and the capability
    // module it is a member of. What a KexI export records.
    auto capabilitiesToCall(const ast::FunctionDef& def) const -> std::vector<std::string> {
        std::set<std::string> names;
        if (const auto* needs = requiredCapabilities(def)) {
            for (const auto& [capability, _] : *needs) {
                names.insert(capability);
            }
        }
        if (auto own = m_capabilityOf.find(&def); own != m_capabilityOf.end()) {
            names.insert(own->second);
        }
        return {names.begin(), names.end()};
    }
    // The intrinsics a call to `def` reaches, transitively: what a KexI
    // export records, and what `X.module` judges a function by (#856).
    auto reachedIntrinsicsOf(const ast::FunctionDef& def) const -> std::vector<std::string> {
        const auto found = m_reachedIntrinsics.find(&def);
        return found == m_reachedIntrinsics.end()
                   ? std::vector<std::string>{}
                   : std::vector<std::string>(found->second.begin(), found->second.end());
    }
    // What `X.module` answers, for that call: null for any other.
    auto moduleInfoOf(const ast::DotCall& call) const -> const ModuleInfo* {
        const auto found = m_moduleInfos.find(&call);
        return found == m_moduleInfos.end() ? nullptr : &found->second;
    }
    // The parameters `name` runs, by position: a call is as foul as what it
    // hands them (#142). Nothing is written, so tooling shows it.
    auto transparentParams(const std::string& name) const -> const std::set<std::size_t>* {
        const auto found = m_transparentParams.find(name);
        return found == m_transparentParams.end() || found->second.empty() ? nullptr
                                                                           : &found->second;
    }
    // The chain that explains one requirement, innermost first:
    //   {"deep", "stamp"}, {"stamp", ""}   for `deep requires Clock via stamp`.
    auto capabilityChain(const ast::FunctionDef& def, const std::string& capability) const
        -> std::vector<std::pair<std::string, std::string>> {
        std::vector<std::pair<std::string, std::string>> chain;
        const ast::FunctionDef* at = &def;
        std::set<const ast::FunctionDef*> seen; // a cyclic call graph must still finish
        while (at && seen.insert(at).second) {
            auto found = m_requiredCapabilities.find(at);
            if (found == m_requiredCapabilities.end()) {
                break;
            }
            auto entry = found->second.find(capability);
            if (entry == found->second.end()) {
                break;
            }
            chain.emplace_back(at->name, entry->second.via);
            at = entry->second.viaDef;
        }
        return chain;
    }
    auto isTrait(const std::string& name) const -> bool {
        return m_checker.isTrait(name);
    }
    auto traitRequires(const std::string& trait, const std::string& function) const -> bool {
        return m_checker.traitRequires(trait, function);
    }
    auto traitNeedsDictionary(const std::string& trait) const -> bool {
        return m_checker.traitNeedsDictionary(trait);
    }
    auto functionSignatures(const ast::FunctionDef* function) const
        -> const std::vector<Signature>*;
    auto displaySignature(const std::string& name, const Signature& signature) const
        -> std::string {
        return m_checker.displaySignature(name, signature);
    }
    auto resolvedCalls() const
        -> const std::unordered_map<const ast::DotCall*, ResolvedCallTarget>&;
    auto resolvedTraits() const
        -> const std::unordered_map<const ast::MakeDef*, std::vector<std::string>>& {
        return m_checker.resolvedTraits();
    }
    auto captureCalls() const -> const std::unordered_map<const ast::Expr*, const ast::Expr*>& {
        return m_checker.captureCalls();
    }
    auto letterReceiverCalls() const
        -> const std::unordered_map<const ast::Expr*, const ast::Expr*>& {
        return m_checker.letterReceiverCalls();
    }
    auto defaultedCalls() const -> const std::unordered_map<const ast::Expr*, const ast::Expr*>& {
        return m_checker.defaultedCalls();
    }
    auto liftedOperators() const
        -> const std::unordered_map<const ast::Expr*, const ast::ExprPtr*>& {
        return m_checker.liftedOperators();
    }
    auto selectedCallSignatures() const -> const std::unordered_map<const ast::Expr*, Signature>& {
        return m_checker.selectedCallSignatures();
    }
    auto shownThroughDistinct() const -> const ShownThrough& {
        return m_checker.shownThroughDistinct();
    }
    auto decidedCalls() const
        -> const std::unordered_map<const ast::Expr*, TypeChecker::DecidedCall>& {
        return m_checker.decidedCalls();
    }
    // The blocks whose body has no effect a fused loop could reorder
    // (recordPureBlocks): what the list passes may run in another order.
    auto pureBlocks() const -> const std::unordered_set<const ast::Lambda*>& {
        return m_pureBlocks;
    }
    // The trait a parameter is declared as, or "".
    auto parameterTraitOf(const ast::Param& param) const -> std::string {
        const auto found = m_checker.parameterTraits().find(&param);
        return found == m_checker.parameterTraits().end() ? std::string{} : found->second;
    }
    // Whether a parameter's type, written on it or in a declaration above, is
    // a trait: no test on a value tells whether it takes it.
    auto takesTrait(const ast::Param& param) const -> bool {
        return m_checker.traitTypedParameters().contains(&param);
    }
    // The trait a type spelling written in module `scope` names, or "".
    auto traitWrittenAs(const std::string& scope, const std::string& written) const -> std::string {
        return m_checker.traitWrittenAs(scope, written);
    }
    // The module constant a bare name names, or "".
    auto referencedConstantOf(const ast::Expr& name) const -> std::string {
        const auto found = m_checker.referencedConstants().find(&name);
        return found == m_checker.referencedConstants().end() ? std::string{} : found->second;
    }
    // Whether an integer literal is one a Float takes (decision 2), so a
    // backend emits it as a float.
    auto literalIsFloat(const ast::Expr& literal) const -> bool {
        return m_checker.floatLiterals().contains(&literal);
    }
    // Whether an argument is passed as `Just(value)`: a plain `T` given for a
    // defaulted `T?` parameter (kexhq/kex#446).
    auto passedAsJust(const ast::Expr& argument) const -> bool {
        return m_checker.justArguments().contains(&argument);
    }
    // Whether a type's name is the receiver of a call that goes to the type
    // value: a function `make Type<X>` declares (`Point` in `Point.origin`).
    auto calledTypeValue(const ast::Expr& receiver) const -> bool {
        return m_checker.calledTypeValues().contains(&receiver);
    }
    // The letters a function takes its types for, the types a call passes,
    // and the letter a call goes through (§12 step 7: `A.identity`).
    auto typeParametersOf(const ast::FunctionDef& def) const -> std::vector<std::string> {
        const auto found = m_checker.typeParameters().find(&def);
        return found == m_checker.typeParameters().end() ? std::vector<std::string>{}
                                                         : found->second;
    }
    auto typeArgumentsOf(const ast::Expr& call) const -> const std::vector<TypeArgument>* {
        const auto found = m_checker.typeArguments().find(&call);
        return found == m_checker.typeArguments().end() ? nullptr : &found->second;
    }
    auto typeArgumentsOf(const ast::DotCall& call) const -> const std::vector<TypeArgument>* {
        const auto found = m_checker.functionTypeArguments().find(&call);
        return found == m_checker.functionTypeArguments().end() ? nullptr : &found->second;
    }
    auto typeVariableReceiverOf(const ast::Expr& call) const -> std::string {
        const auto found = m_checker.typeVariableReceivers().find(&call);
        return found == m_checker.typeVariableReceivers().end() ? std::string{} : found->second;
    }
    // The function a bare call names, or "".
    auto calledFunctionOf(const ast::Expr& call) const -> std::string {
        const auto found = m_checker.calledFunctions().find(&call);
        return found == m_checker.calledFunctions().end() ? std::string{} : found->second;
    }
    // The record a written type annotation names, or "".
    auto recordAnnotatedBy(const ast::TypeExpr& type) const -> std::string {
        const auto found = m_checker.annotatedRecords().find(&type);
        return found == m_checker.annotatedRecords().end() ? std::string{} : found->second;
    }
    // The record a named record pattern names, or "".
    auto recordOfPattern(const ast::RecordPattern& pattern) const -> std::string {
        const auto found = m_checker.recordPatterns().find(&pattern);
        return found == m_checker.recordPatterns().end() ? std::string{} : found->second;
    }
    // The record a construction builds, or "".
    auto recordConstructedBy(const ast::Expr& construction) const -> std::string {
        const auto found = m_checker.constructedRecords().find(&construction);
        return found == m_checker.constructedRecords().end() ? std::string{} : found->second;
    }
    auto declaredTypeOf(const ast::TypeExpr& type) const -> StructuredType {
        return m_checker.declaredTypeOf(type);
    }
    auto expandDeclared(StructuredType type) const -> StructuredType {
        return m_checker.expandDeclared(std::move(type));
    }
    auto annotationSpelling(const ast::TypeExpr& type) const -> std::string {
        return m_checker.annotationSpelling(type);
    }
    auto typeTestOf(const std::string& scope, const std::string& written) const -> TypeTest {
        return m_checker.typeTestOf(scope, written);
    }
    // The trait a function's `make` is for, or "".
    auto makeTargetTraitOf(const ast::FunctionDef& function) const -> std::string {
        const auto found = m_checker.makeTargetTraits().find(&function);
        return found == m_checker.makeTargetTraits().end() ? std::string{} : found->second;
    }
    // The `Type<X>` that `pattern`, a parameter written as a bare type name,
    // takes; null for any other pattern.
    auto typeSelectorOf(const ast::Pattern& pattern) const -> TypePtr {
        const auto found = m_checker.typeSelectorPatterns().find(&pattern);
        return found == m_checker.typeSelectorPatterns().end() ? nullptr : found->second;
    }
    auto dictionaryTypeOf(const ast::Expr& value) const -> std::string {
        return m_checker.dictionaryTypeOf(value);
    }
    auto patternBindings() const -> const std::vector<TypeChecker::PatternBinding>& {
        return m_checker.patternBindings();
    }
    auto staticTypeOfCalls() const
        -> const std::unordered_map<const ast::DotCall*, StaticTypeAnswer>& {
        return m_checker.staticTypeOfCalls();
    }
    auto referencedModules() const -> const std::unordered_set<std::string>& {
        return m_checker.referencedModules();
    }

private:
    bool m_analyzed = false;
    // The purity walk: which effects run where, by the functions the checker
    // says each call runs, and where `break` and `next` may stand.
    template <typename Item>
    auto analyzeItem(const Item& item) -> void;
    auto analyzeModule(const ast::ModuleDef& mod) -> void;
    auto analyzeFunctionDef(const ast::FunctionDef& def) -> void;
    auto analyzeExpr(const ast::Expr& expr) -> void;
    auto analyzeBody(const std::vector<ast::ExprPtr>& body) -> void;
    // Whether a bare call, tagged literal or bare zero-parameter function
    // runs a foul function, by the declaration the checker chose for it.
    auto callsFoul(const ast::Expr& call) const -> bool;
    // The foul function a dot call names through a module (`IO.printLine`), or
    // the backend's own it calls (`BEAM.lists.reverse`), "" for any other
    // call. A direct backend call is always foul: nothing says what an Erlang
    // function does.
    auto foulModuleCall(const ast::Expr& expr) const -> std::string;
    // The backend function `BEAM.x.y` calls, "" for any other expression.
    auto foreignCall(const ast::Expr& expr) const -> std::string;
    auto recordPureBlocks(const ast::Program& program) -> void;
    // A record declared twice in one module (or at top level), or under a
    // type's name.
    template <typename Items>
    auto reportDuplicateRecords(const Items& items) -> void;

    // Records which member of which module is foul, for the modules declared
    // in THIS compilation unit, so a call can be checked against a module
    // declared later in the file. Imported modules answer the
    // same question through `isExportFoul`.
    auto collectModuleMemberEffects(const ast::Program& program) -> void;
    // Whether `module.member` is a foul function, consulting local modules
    // first and imported interfaces second. This is the ONLY purity question
    // asked about a qualified call — there is no module-level foulness.
    auto isQualifiedCallFoul(const std::string& module, const std::string& member) const -> bool;
    // The foul functions declared at top level, by name: what a guard's
    // `x.name` (UFCS) is checked against.
    std::unordered_set<std::string> m_topLevelFoul;
    // The `using` directives in scope, innermost last: the file's own, then
    // those of each module being analyzed.
    std::vector<const ast::UsingBlock*> m_usings;

    // Foulness spread through the call graph, after the purity walk.
    auto computeTransitiveEffects(const ast::Program& program) -> void;
    // Post-typechecking enrichment: feed resolved call isFoul into the
    // transitive set and re-check guards.
    auto enrichEffectsFromResolvedCalls(const ast::Program& program) -> void;
    // Qualified names of every module declared `capability` (kexhq/kex#143).
    std::unordered_set<std::string> m_capabilityModules;
    // Which capabilities each function needs, and why: the value maps a
    // capability to the callee that introduced the requirement, or "" when
    // the function reaches the capability itself. One witness per pair is
    // enough to print the chain that explains an otherwise invisible
    // requirement — nothing is annotated, so the explanation is the only
    // place a reader can learn it.
    std::unordered_map<const ast::FunctionDef*, std::map<std::string, CapabilityReason>>
        m_requiredCapabilities;
    // The capability module each function is a member of, for those that are.
    std::unordered_map<const ast::FunctionDef*, std::string> m_capabilityOf;
    auto computeCapabilityRequirements(const ast::Program& program) -> void;
    // The intrinsics each function reaches, transitively (#856), as
    // ModuleFunctionInfo::intrinsics writes them.
    std::unordered_map<const ast::FunctionDef*, std::set<std::string>> m_reachedIntrinsics;
    auto computeReachedIntrinsics(const ast::Program& program) -> void;
    // What each `X.module` answers, by its call (#857).
    std::unordered_map<const ast::DotCall*, ModuleInfo> m_moduleInfos;
    auto collectModuleInfos(const ast::Program& program) -> void;
    std::vector<const BackendTable*> m_targetBackends;
    auto warnUnsupportedCalls(const ast::Program& program) -> void;
    auto checkEffectFlow(const ast::Program& program) -> void;
    // Refuses `Kex.BUILD_ARGS` read where the program runs (kexhq/kex#1059).
    auto reportBuildArgsAtRuntime() -> void;
    // Each function's effect-transparent parameters, by position: the ones
    // it runs (checkEffectFlow).
    std::unordered_map<std::string, std::set<std::size_t>> m_transparentParams;

    // Loop control
    auto checkLoopControl(SourceLocation loc, const std::string& keyword) -> void;

    // Helpers
    auto error(diag::Code code, SourceLocation loc, diag::Args args = {}) -> void;

    std::vector<Diagnostic> m_diagnostics;
    TypeChecker m_checker;
    const ImportedInterfaces* m_importedInterfaces = nullptr;
    std::function<bool(const std::string&, const std::string&)> m_moduleLocator;
    std::vector<std::string> m_entryFiles;
    bool m_missingModuleIsError = true;
    bool m_indexesNames = false;
    NameIndex m_nameIndex;
    bool m_inFoulContext = false;

    // break/next bind to the nearest enclosing Loop marker, but a Closure
    // marker in between makes them illegal — they don't cross into a
    // do-block passed to another function. `match`/`receive` clauses don't
    // push a marker, so break/next see through them to the loop.
    enum class LoopScope { Loop, Closure };
    std::vector<LoopScope> m_loopScopes;

    // Transitive effect state — populated by computeTransitiveEffects,
    // enriched by enrichEffectsFromResolvedCalls after type checking.
    std::unordered_map<std::string, std::set<std::string>> m_callGraph;
    std::unordered_set<std::string> m_transitivelyFoul;
    std::unordered_set<const ast::Lambda*> m_pureBlocks;

    // Foul members of modules declared in this unit, keyed by the module's
    // bare name — nested modules are addressed by their own name (`File`, not
    // `FS.File`), matching how imported interfaces register them.
    std::unordered_map<std::string, std::unordered_set<std::string>> m_localModuleFoulMembers;
};

} // namespace kex::semantic
