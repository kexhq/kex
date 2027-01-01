#include "hir.hxx"

#include "../ast/call_form.hxx"
#include "../ast/walk.hxx"
#include "../semantic/analyzer.hxx"
#include "../common/well_known.hxx"

namespace kex::hir {

namespace {

auto kindOf(semantic::CallKind kind) -> TargetKind {
    using Kind = semantic::CallKind;
    switch (kind) {
        case Kind::Constructor: return TargetKind::Constructor;
        case Kind::FieldRead: return TargetKind::FieldRead;
        case Kind::ModuleReference: return TargetKind::ModuleReference;
        case Kind::TraitFunction: return TargetKind::TraitFunction;
        case Kind::ValueCall: return TargetKind::ValueCall;
        case Kind::Dispatch: return TargetKind::Dispatch;
        case Kind::Conversion: return TargetKind::Conversion;
        case Kind::TypeReference: return TargetKind::TypeReference;
        case Kind::Builtin: return TargetKind::Builtin;
        case Kind::Operator: return TargetKind::Operator;
        case Kind::MakeFunction: return TargetKind::MakeFunction;
        case Kind::ModuleFunction: return TargetKind::ModuleFunction;
        case Kind::Hidden: return TargetKind::Hidden;
        case Kind::Foreign: return TargetKind::Foreign;
        case Kind::Intrinsic: return TargetKind::Intrinsic;
        case Kind::FunctionReference: return TargetKind::FunctionReference;
        case Kind::TypeTest: return TargetKind::TypeTest;
    }
    return TargetKind::Undecided;
}

// The call node inside `expr` — the DotCall, FunctionCall, BinaryOp or UnaryOp a
// pass holding only the node looks a target up by — or null.
auto callNodeOf(const ast::Expr& expr) -> const void* {
    if (const auto* call = std::get_if<ast::DotCall>(&expr.kind)) {
        return call;
    }
    if (const auto* call = std::get_if<ast::FunctionCall>(&expr.kind)) {
        return call;
    }
    if (const auto* op = std::get_if<ast::BinaryOp>(&expr.kind)) {
        return op;
    }
    if (const auto* op = std::get_if<ast::UnaryOp>(&expr.kind)) {
        return op;
    }
    return nullptr;
}

const Target kUndecided{};

// The declaration a call was bound to, as `--dump-hir` shows it: what declares
// it (`make Integer`, `module Shop` or `(top level)`) and where, so a tool
// can tell the program's own `clamp` from the standard library's
// (kexhq/kex#1596).
auto declarationOf(const semantic::Signature& signature) -> std::string {
    const bool receiver =
        !signature.params.empty() && signature.paramNames.size() < signature.params.size();
    std::string owner = receiver ? "make " + semantic::typeToString(signature.params.front())
                        : !signature.declaringModule.empty() ? "module " + signature.declaringModule
                                                             : std::string("(top level)");
    if (signature.declaredAt.line > 0) {
        owner += " at " + std::string(signature.declaredAt.file) + ":" +
                 std::to_string(signature.declaredAt.line) + ":" +
                 std::to_string(signature.declaredAt.column);
    }
    return owner;
}

} // namespace

Program::Program(const ast::Program& ast, const semantic::Analyzer& analysis)
    : m_ast(&ast),
      m_analysis(&analysis),
      m_types(&analysis.typeMap()),
      m_typeOfAnswers(&analysis.staticTypeOfCalls()),
      m_selected(&analysis.selectedCallSignatures()),
      m_shownThrough(&analysis.shownThroughDistinct()),
      m_inheritedDefaults(&analysis.checker().inheritedDefaults()),
      m_inseparableOverloads(&analysis.checker().inseparableOverloads()),
      m_rivalFunctions(&analysis.checker().rivalFunctions()),
      m_stringPatterns(&analysis.checker().stringPatterns()),
      m_formOnlyTypePatterns(&analysis.checker().formOnlyTypePatterns()),
      m_constantPatterns(&analysis.checker().constantPatterns()),
      m_patternConstructors(&analysis.checker().patternConstructors()),
      m_makeTargets(&analysis.checker().makeTargetIdentities()),
      m_parameterTypes(&analysis.checker().parameterTypes()),
      m_boundPatternTypes(&analysis.checker().boundPatternTypes()),
      m_clauseTypes(&analysis.checker().clauseTypes()) {
    // A plain function called `x.f(a)`: from here on `f(x, a)`, the form that names it. The caller
    // holds the Program mutably, as for the checker's own notes on the tree.
    for (const auto& [expr, _] : analysis.checker().calledFunctions()) {
        if (std::holds_alternative<ast::DotCall>(expr->kind)) {
            ast::callPlainFunction(const_cast<ast::Expr&>(*expr));
        }
    }
    // An imported target names the function; what else the checker decided
    // fills in the rest. Keyed by node and by expression alike.
    const auto record = [&](const ast::Expr& expr, Target target) {
        if (const auto* node = callNodeOf(expr)) {
            m_targets.emplace(node, target);
        }
        m_targets.emplace(&expr, std::move(target));
    };
    // A function reference takes the arity of the form the checker chose
    // (`~ENV.get` is `get(key)`, not `get(key, default)`), -1 when it chose
    // none (kexhq/kex#1302).
    const auto& captured = analysis.checker().captureSignatures();
    const auto referenceArity = [&](const ast::Expr& expr) {
        const auto found = captured.find(&expr);
        return found == captured.end() ? -1 : static_cast<int>(found->second.params.size());
    };
    for (const auto& [expr, decided] : analysis.decidedCalls()) {
        record(
            *expr,
            {kindOf(decided.kind), decided.backendModule, decided.function,
             (decided.kind == semantic::CallKind::FunctionReference ? referenceArity(*expr) : 0),
             decided.owner, false, decided.operands, decided.negated, decided.onThis, false, false,
             decided.swapped});
    }
    for (const auto& [expr, signature] : analysis.selectedCallSignatures()) {
        (void)signature;
        if (!m_targets.contains(expr)) {
            record(*expr, {TargetKind::Selected});
        }
    }
    // An imported target names the function. A call can also carry a more
    // specific decision (`Process.spawn`: a Builtin whose owner is the
    // state's type); that kind and owner stay, with the function added.
    for (const auto& [call, resolved] : analysis.resolvedCalls()) {
        auto& target = m_targets[call];
        if (target.kind == TargetKind::Undecided || target.kind == TargetKind::Selected) {
            target.kind = TargetKind::Imported;
        }
        target.module = resolved.backendModule;
        target.function = resolved.backendFunction;
        target.arity = resolved.backendArity;
        target.servingCast = resolved.isServingCast;
        target.servingRefusable = resolved.servingRefusable;
        target.servingSlot = resolved.servingSlot;
        // The receiver type whose own function answers: proven for an imported
        // one, the winner's receiver for this unit's own make block (what
        // lowering's receiverOwner reads), by its identity. A trait is no
        // such type: `this.showValue` in Showable's own `to` is the value's
        // `showValue`, which BEAM reaches through the trait's dictionary.
        target.receiverHead = resolved.staticReceiverHead;
        if (target.receiverHead.empty() && resolved.passesReceiver &&
            !resolved.localDispatchTypes.empty()) {
            target.receiverHead =
                analysis.typeTestOf("", resolved.localDispatchTypes.front()).writtenIdentity;
        }
        if (analysis.checker().isTrait(target.receiverHead)) {
            target.receiverHead.clear();
        }
    }
    collectSites();
}

Program::Program(
    const ast::Program& ast,
    const std::unordered_map<const ast::Expr*, Target>& targets,
    std::unique_ptr<Answers> answers)
    : m_ast(&ast), m_owned(std::move(answers)) {
    m_types = &m_owned->types;
    m_typeOfAnswers = &m_owned->typeOfAnswers;
    m_selected = &m_owned->selected;
    m_shownThrough = &m_owned->shownThroughDistinct;
    m_inheritedDefaults = &m_owned->inheritedDefaults;
    m_inseparableOverloads = &m_owned->inseparableOverloads;
    m_rivalFunctions = &m_owned->rivalFunctions;
    m_stringPatterns = &m_owned->stringPatterns;
    m_formOnlyTypePatterns = &m_owned->formOnlyTypePatterns;
    m_constantPatterns = &m_owned->constantPatterns;
    m_patternConstructors = &m_owned->patternConstructors;
    m_typeSelectors = &m_owned->typeSelectors;
    m_makeTargets = &m_owned->makeTargets;
    m_parameterTypes = &m_owned->parameterTypes;
    m_boundPatternTypes = &m_owned->boundPatternTypes;
    m_clauseTypes = &m_owned->clauseTypes;
    for (const auto& [expr, target] : targets) {
        if (const auto* node = callNodeOf(*expr)) {
            m_targets.emplace(node, target);
        }
        m_targets.emplace(expr, target);
    }
    collectSites();
}

auto Program::collectSites() -> void {
    for (const auto& [expr, signature] : *m_selected) {
        if (const auto* node = callNodeOf(*expr)) {
            m_selectedByNode.emplace(node, &signature);
        }
    }
    const auto& ast = *m_ast;
    // Every call site, in source order.
    const auto visit = [&](const auto& self, const ast::Expr& expr) -> void {
        std::string callee;
        if (const auto* call = std::get_if<ast::DotCall>(&expr.kind)) {
            callee = call->name;
        } else if (const auto* call = std::get_if<ast::FunctionCall>(&expr.kind)) {
            callee = call->name;
        }
        if (!callee.empty()) {
            const auto& target = targetOf(expr);
            std::string shown = target.owner;
            if (!target.function.empty()) {
                shown = (target.module.empty() ? std::string("(local)") : target.module) + ":" +
                        target.function + "/" + std::to_string(target.arity);
            } else if (const auto* selected = selectedSignatureOf(expr);
                       selected && shown.empty()) {
                shown = declarationOf(*selected);
            }
            m_sites.push_back({&expr, std::move(callee), target.kind, std::move(shown)});
        }
        ast::forEachChild(expr, [&](const ast::ExprPtr& child) {
            if (child) {
                self(self, *child);
            }
        });
    };
    ast::forEachBodyExpr(ast, [&](const ast::Expr& expr) { visit(visit, expr); });
}

auto Program::pureBlock(const ast::Lambda& block) const -> bool {
    return m_analysis && m_analysis->pureBlocks().contains(&block);
}

auto Program::targetOf(const ast::Expr& call) const -> const Target& {
    if (const auto* node = callNodeOf(call)) {
        if (const auto found = m_targets.find(node); found != m_targets.end()) {
            return found->second;
        }
    }
    const auto found = m_targets.find(&call);
    return found == m_targets.end() ? kUndecided : found->second;
}

auto Program::targetOf(const ast::DotCall& call) const -> const Target& {
    const auto found = m_targets.find(&call);
    return found == m_targets.end() ? kUndecided : found->second;
}

auto Program::targetOf(const ast::FunctionCall& call) const -> const Target& {
    const auto found = m_targets.find(&call);
    return found == m_targets.end() ? kUndecided : found->second;
}

auto Program::targetOf(const ast::BinaryOp& op) const -> const Target& {
    const auto found = m_targets.find(&op);
    return found == m_targets.end() ? kUndecided : found->second;
}

auto Program::targetOf(const ast::UnaryOp& op) const -> const Target& {
    const auto found = m_targets.find(&op);
    return found == m_targets.end() ? kUndecided : found->second;
}

auto Program::receiverTypeOf(const ast::Expr& call) const -> std::string {
    const auto& target = targetOf(call);
    if (target.kind == TargetKind::MakeFunction) {
        return target.owner.substr(0, target.owner.find('<'));
    }
    const auto signature = m_selected->find(&call);
    if (signature == m_selected->end() || signature->second.params.empty()) {
        return {};
    }
    const auto* named = std::get_if<semantic::NamedType>(&signature->second.params.front()->kind);
    if (!named) {
        return {};
    }
    // Only where the call's receiver is of that type too: a signature
    // selected for a receiver that is not (a generic `"${x}"` choosing
    // Binary's `showValue` for a String) names no type the call is on.
    const auto* function = std::get_if<ast::DotCall>(&call.kind);
    const auto receiver = function && function->receiver ? typeOf(*function->receiver) : nullptr;
    const auto* receiverNamed =
        receiver ? std::get_if<semantic::NamedType>(&receiver->kind) : nullptr;
    // One type, however its module spells it (`Shared` and `Process.Shared`):
    // by its last segment, as receiverCoversHead compares heads.
    const auto last = [](const std::string& name) {
        return std::string_view(name).substr(name.rfind('.') + 1);
    };
    return receiverNamed && last(receiverNamed->name) == last(named->name) ? named->name
                                                                           : std::string{};
}

auto Program::resolvedTargetOf(const ast::DotCall& call) const
    -> const semantic::ResolvedCallTarget* {
    if (!m_analysis) {
        return nullptr;
    }
    const auto& resolved = m_analysis->resolvedCalls();
    const auto found = resolved.find(&call);
    return found == resolved.end() ? nullptr : &found->second;
}

auto Program::decidesEveryCall() const -> bool {
    if (!m_analysis || !m_analysis->analyzed()) {
        return false;
    }
    const auto& diagnostics = m_analysis->diagnostics();
    return std::none_of(diagnostics.begin(), diagnostics.end(), [](const auto& diagnostic) {
        return diagnostic.level == semantic::Diagnostic::Level::Error;
    });
}

auto Program::liftedOperatorOf(const ast::Expr& op) const -> const ast::ExprPtr* {
    if (!m_analysis) {
        return nullptr;
    }
    const auto& lifted = m_analysis->liftedOperators();
    const auto found = lifted.find(&op);
    return found == lifted.end() ? nullptr : found->second;
}

auto Program::captureCallOf(const ast::Expr& capture) const -> const ast::Expr* {
    if (!m_analysis) {
        return nullptr;
    }
    const auto& calls = m_analysis->captureCalls();
    const auto found = calls.find(&capture);
    return found == calls.end() ? nullptr : found->second;
}

auto Program::letterReceiverCallOf(const ast::Expr& call) const -> const ast::Expr* {
    if (!m_analysis) {
        return nullptr;
    }
    const auto& calls = m_analysis->letterReceiverCalls();
    const auto found = calls.find(&call);
    return found == calls.end() ? nullptr : found->second;
}

auto Program::defaultedCallOf(const ast::Expr& name) const -> const ast::Expr* {
    if (!m_analysis) {
        return nullptr;
    }
    const auto& calls = m_analysis->defaultedCalls();
    const auto found = calls.find(&name);
    return found == calls.end() ? nullptr : found->second;
}

auto Program::dictionaryTypeOf(const ast::Expr& value) const -> std::string {
    return m_analysis ? m_analysis->dictionaryTypeOf(value) : std::string{};
}

auto Program::takesTrait(const ast::Param& param) const -> bool {
    return m_analysis && m_analysis->takesTrait(param);
}

auto Program::parameterTraitOf(const ast::Param& param) const -> std::string {
    return m_analysis ? m_analysis->parameterTraitOf(param) : std::string{};
}

auto Program::makeTargetTraitOf(const ast::FunctionDef& function) const -> std::string {
    return m_analysis ? m_analysis->makeTargetTraitOf(function) : std::string{};
}

auto Program::traitWrittenAs(const std::string& scope, const std::string& written) const
    -> std::string {
    return m_analysis ? m_analysis->traitWrittenAs(scope, written) : std::string{};
}

auto Program::calledFunctionOf(const ast::Expr& call) const -> std::string {
    return m_analysis ? m_analysis->calledFunctionOf(call) : std::string{};
}

auto Program::referencedConstantOf(const ast::Expr& name) const -> std::string {
    return m_analysis ? m_analysis->referencedConstantOf(name) : std::string{};
}

auto Program::literalIsFloat(const ast::Expr& literal) const -> bool {
    return m_analysis && m_analysis->literalIsFloat(literal);
}

auto Program::passedAsJust(const ast::Expr& argument) const -> bool {
    return m_analysis && m_analysis->passedAsJust(argument);
}

auto Program::calledTypeValue(const ast::Expr& receiver) const -> bool {
    return m_analysis && m_analysis->calledTypeValue(receiver);
}

auto Program::typeParametersOf(const ast::FunctionDef& def) const -> std::vector<std::string> {
    return m_analysis ? m_analysis->typeParametersOf(def) : std::vector<std::string>{};
}

auto Program::typeArgumentsOf(const ast::Expr& call) const
    -> const std::vector<semantic::TypeArgument>* {
    return m_analysis ? m_analysis->typeArgumentsOf(call) : nullptr;
}

auto Program::typeArgumentsOf(const ast::DotCall& call) const
    -> const std::vector<semantic::TypeArgument>* {
    return m_analysis ? m_analysis->typeArgumentsOf(call) : nullptr;
}

auto Program::typeVariableReceiverOf(const ast::Expr& call) const -> std::string {
    return m_analysis ? m_analysis->typeVariableReceiverOf(call) : std::string{};
}

auto Program::recordOf(const ast::Expr& expr) const -> std::string {
    // A construction typed as a distinct type still builds its record.
    if (m_analysis) {
        if (auto built = m_analysis->recordConstructedBy(expr); !built.empty()) {
            return built;
        }
    }
    const auto type = typeOf(expr);
    const auto* named = type ? std::get_if<semantic::NamedType>(&type->kind) : nullptr;
    return named ? named->name : std::string{};
}

auto Program::declaredTypeOf(const ast::TypeExpr& type) const -> semantic::StructuredType {
    return m_analysis ? m_analysis->declaredTypeOf(type) : semantic::StructuredType{"Any", {}};
}

auto Program::expandDeclared(semantic::StructuredType type) const -> semantic::StructuredType {
    return m_analysis ? m_analysis->expandDeclared(std::move(type)) : type;
}

auto Program::annotationSpelling(const ast::TypeExpr& type) const -> std::string {
    return m_analysis ? m_analysis->annotationSpelling(type) : std::string{};
}

auto Program::typeTestOf(const std::string& scope, const std::string& written) const
    -> semantic::TypeTest {
    return m_analysis ? m_analysis->typeTestOf(scope, written) : semantic::TypeTest{};
}

auto Program::recordAnnotatedBy(const ast::TypeExpr& type) const -> std::string {
    return m_analysis ? m_analysis->recordAnnotatedBy(type) : std::string{};
}

auto Program::recordOfPattern(const ast::RecordPattern& pattern) const -> std::string {
    return m_analysis ? m_analysis->recordOfPattern(pattern) : std::string{};
}

auto Program::traitsOf(const ast::MakeDef& make) const -> const std::vector<std::string>* {
    if (!m_analysis) {
        return nullptr;
    }
    const auto& resolved = m_analysis->resolvedTraits();
    const auto found = resolved.find(&make);
    return found == resolved.end() ? nullptr : &found->second;
}

auto Program::inheritedDefaultsOf(const ast::MakeDef& make) const
    -> const std::vector<semantic::InheritedDefault>* {
    const auto found = m_inheritedDefaults->find(&make);
    return found == m_inheritedDefaults->end() ? nullptr : &found->second;
}

auto Program::inseparableOverloadsOf(const ast::FunctionDef& function) const
    -> const semantic::InseparableOverloads::mapped_type* {
    const auto found = m_inseparableOverloads->find(&function);
    return found == m_inseparableOverloads->end() ? nullptr : &found->second;
}

auto Program::rivalsOf(const ast::FunctionDef& function) const
    -> const semantic::RivalFunctions::mapped_type* {
    const auto found = m_rivalFunctions->find(&function);
    return found == m_rivalFunctions->end() ? nullptr : &found->second;
}

auto Program::valueTestOf(const ast::TypeExpr& type) const -> semantic::ValueTestPtr {
    if (m_analysis) {
        return m_analysis->checker().valueTestOf(type);
    }
    if (!m_owned) {
        return nullptr;
    }
    const auto found = m_owned->valueTests.find(&type);
    return found == m_owned->valueTests.end() ? nullptr : found->second;
}

auto Program::makeTargetsOf(const ast::MakeDef& make) const -> const std::vector<std::string>* {
    const auto found = m_makeTargets->find(&make);
    return found == m_makeTargets->end() ? nullptr : &found->second;
}

auto Program::destructuresString(const ast::Pattern& pattern) const -> bool {
    return m_stringPatterns->contains(&pattern);
}

auto Program::matchesConstant(const ast::Pattern& pattern) const -> bool {
    return m_constantPatterns->contains(&pattern);
}

auto Program::patternConstructorOf(const ast::Pattern& pattern) const -> std::string {
    const auto found = m_patternConstructors->find(&pattern);
    return found == m_patternConstructors->end() ? std::string{} : found->second;
}

auto Program::testsFormOnly(const ast::Pattern& pattern) const -> bool {
    return m_formOnlyTypePatterns->contains(&pattern);
}

auto Program::typeOfAnswer(const ast::DotCall& call) const -> const semantic::StaticTypeAnswer* {
    const auto found = m_typeOfAnswers->find(&call);
    return found == m_typeOfAnswers->end() ? nullptr : &found->second;
}

auto Program::moduleInfoOf(const ast::DotCall& call) const -> const semantic::ModuleInfo* {
    return m_analysis ? m_analysis->moduleInfoOf(call) : nullptr;
}

auto Program::supportsNameOf(const ast::DotCall& call) const -> const std::string* {
    if (!m_analysis) {
        return nullptr;
    }
    const auto& calls = m_analysis->checker().supportsCalls();
    const auto found = calls.find(&call);
    return found == calls.end() ? nullptr : &found->second;
}

auto Program::selectedSignatureOf(const ast::Expr& call) const -> const semantic::Signature* {
    const auto found = m_selected->find(&call);
    return found == m_selected->end() ? nullptr : &found->second;
}

auto Program::shownThroughOf(const ast::Expr& call) const
    -> const std::vector<std::pair<std::size_t, std::string>>* {
    const auto found = m_shownThrough->find(&call);
    return found == m_shownThrough->end() ? nullptr : &found->second;
}

auto Program::shownThroughOf(const ast::Expr& call, std::size_t index) const -> const std::string* {
    const auto* shown = shownThroughOf(call);
    if (!shown) {
        return nullptr;
    }
    for (const auto& [position, type] : *shown) {
        if (position == index) {
            return &type;
        }
    }
    return nullptr;
}

auto Program::selectedSignatureOf(const ast::FunctionCall& call) const
    -> const semantic::Signature* {
    const auto found = m_selectedByNode.find(&call);
    return found == m_selectedByNode.end() ? nullptr : found->second;
}

auto Program::selectedSignatureOf(const ast::DotCall& call) const -> const semantic::Signature* {
    const auto found = m_selectedByNode.find(&call);
    return found == m_selectedByNode.end() ? nullptr : found->second;
}

auto Program::selectedParameterSpellingOf(const ast::DotCall& call) const -> std::string {
    const auto* selected = selectedSignatureOf(call);
    if (!selected || selected->params.empty()) {
        return {};
    }
    std::string spelled;
    for (const auto& param : selected->params) {
        if (!param) {
            return {};
        }
        if (!spelled.empty()) {
            spelled += ",";
        }
        spelled += semantic::typeToString(param);
    }
    return spelled;
}

namespace {

// The answer of the newest program that answers for `node` (ProgramSet::push
// indexes them), else the base's, when `answered` accepts it.
template <typename Answer, typename Ask, typename Answered>
auto newestAnswer(
    const std::unordered_map<const void*, const Program*>& owners,
    const void* node,
    const Program* base,
    Answer none,
    Ask ask,
    Answered answered) -> Answer {
    if (const auto owner = owners.find(node); owner != owners.end()) {
        if (auto answer = ask(*owner->second); answered(answer)) {
            return answer;
        }
    }
    if (base) {
        if (auto answer = ask(*base); answered(answer)) {
            return answer;
        }
    }
    return none;
}

} // namespace

auto ProgramSet::targetOf(const ast::Expr& expr) const -> const Target& {
    return *newestAnswer<const Target*>(
        m_owners, &expr, m_base, &kUndecided, [&](const Program& p) { return &p.targetOf(expr); },
        [](const Target* t) { return t->kind != TargetKind::Undecided; });
}

auto ProgramSet::targetOf(const ast::DotCall& call) const -> const Target& {
    return *newestAnswer<const Target*>(
        m_owners, &call, m_base, &kUndecided, [&](const Program& p) { return &p.targetOf(call); },
        [](const Target* t) { return t->kind != TargetKind::Undecided; });
}

auto ProgramSet::targetOf(const ast::FunctionCall& call) const -> const Target& {
    return *newestAnswer<const Target*>(
        m_owners, &call, m_base, &kUndecided, [&](const Program& p) { return &p.targetOf(call); },
        [](const Target* t) { return t->kind != TargetKind::Undecided; });
}

auto ProgramSet::targetOf(const ast::BinaryOp& op) const -> const Target& {
    return *newestAnswer<const Target*>(
        m_owners, &op, m_base, &kUndecided, [&](const Program& p) { return &p.targetOf(op); },
        [](const Target* t) { return t->kind != TargetKind::Undecided; });
}

auto ProgramSet::targetOf(const ast::UnaryOp& op) const -> const Target& {
    return *newestAnswer<const Target*>(
        m_owners, &op, m_base, &kUndecided, [&](const Program& p) { return &p.targetOf(op); },
        [](const Target* t) { return t->kind != TargetKind::Undecided; });
}

auto ProgramSet::typeOf(const ast::Expr& expr) const -> semantic::TypePtr {
    return newestAnswer<semantic::TypePtr>(
        m_owners, &expr, m_base, nullptr, [&](const Program& p) { return p.typeOf(expr); },
        [](const semantic::TypePtr& t) { return t != nullptr; });
}

auto ProgramSet::referencedConstantOf(const ast::Expr& name) const -> std::string {
    return newestAnswer<std::string>(
        m_owners, &name, m_base, std::string{},
        [&](const Program& p) { return p.referencedConstantOf(name); },
        [](const std::string& s) { return !s.empty(); });
}

auto ProgramSet::literalIsFloat(const ast::Expr& literal) const -> bool {
    return newestAnswer<bool>(
        m_owners, &literal, m_base, false,
        [&](const Program& p) { return p.literalIsFloat(literal); }, [](bool f) { return f; });
}

auto ProgramSet::passedAsJust(const ast::Expr& argument) const -> bool {
    return newestAnswer<bool>(
        m_owners, &argument, m_base, false,
        [&](const Program& p) { return p.passedAsJust(argument); }, [](bool f) { return f; });
}

auto ProgramSet::calledTypeValue(const ast::Expr& receiver) const -> bool {
    return newestAnswer<bool>(
        m_owners, &receiver, m_base, false,
        [&](const Program& p) { return p.calledTypeValue(receiver); }, [](bool f) { return f; });
}

auto ProgramSet::typeArgumentsOf(const ast::Expr& call) const
    -> const std::vector<semantic::TypeArgument>* {
    return newestAnswer<const std::vector<semantic::TypeArgument>*>(
        m_owners, &call, m_base, nullptr, [&](const Program& p) { return p.typeArgumentsOf(call); },
        [](const auto* found) { return found != nullptr; });
}

auto ProgramSet::typeVariableReceiverOf(const ast::Expr& call) const -> std::string {
    return newestAnswer<std::string>(
        m_owners, &call, m_base, std::string{},
        [&](const Program& p) { return p.typeVariableReceiverOf(call); },
        [](const std::string& letter) { return !letter.empty(); });
}

namespace {
auto mayNameType(const ast::Expr& expr) -> bool;
auto typeValueFrom(const ast::Expr& expr, const semantic::TypePtr& type, bool called = false)
    -> std::optional<semantic::StructuredType>;
} // namespace

auto ProgramSet::typeValueOf(const ast::Expr& expr) const
    -> std::optional<semantic::StructuredType> {
    return mayNameType(expr) ? typeValueFrom(expr, typeOf(expr), calledTypeValue(expr))
                             : std::nullopt;
}

auto ProgramSet::recordOf(const ast::Expr& expr) const -> std::string {
    return newestAnswer<std::string>(
        m_owners, &expr, m_base, {}, [&](const Program& p) { return p.recordOf(expr); },
        [](const std::string& r) { return !r.empty(); });
}

auto ProgramSet::receiverTypeOf(const ast::Expr& call) const -> std::string {
    return newestAnswer<std::string>(
        m_owners, &call, m_base, {}, [&](const Program& p) { return p.receiverTypeOf(call); },
        [](const std::string& t) { return !t.empty(); });
}

auto ProgramSet::typeOfAnswer(const ast::DotCall& call) const -> const semantic::StaticTypeAnswer* {
    return newestAnswer<const semantic::StaticTypeAnswer*>(
        m_owners, &call, m_base, nullptr, [&](const Program& p) { return p.typeOfAnswer(call); },
        [](const auto* a) { return a != nullptr; });
}

auto ProgramSet::moduleInfoOf(const ast::DotCall& call) const -> const semantic::ModuleInfo* {
    return newestAnswer<const semantic::ModuleInfo*>(
        m_owners, &call, m_base, nullptr, [&](const Program& p) { return p.moduleInfoOf(call); },
        [](const auto* a) { return a != nullptr; });
}

auto ProgramSet::supportsNameOf(const ast::DotCall& call) const -> const std::string* {
    return newestAnswer<const std::string*>(
        m_owners, &call, m_base, nullptr, [&](const Program& p) { return p.supportsNameOf(call); },
        [](const auto* a) { return a != nullptr; });
}

auto ProgramSet::liftedOperatorOf(const ast::Expr& op) const -> const ast::ExprPtr* {
    return newestAnswer<const ast::ExprPtr*>(
        m_owners, &op, m_base, nullptr, [&](const Program& p) { return p.liftedOperatorOf(op); },
        [](const auto* lifted) { return lifted != nullptr; });
}

auto ProgramSet::captureCallOf(const ast::Expr& capture) const -> const ast::Expr* {
    return newestAnswer<const ast::Expr*>(
        m_owners, &capture, m_base, nullptr,
        [&](const Program& p) { return p.captureCallOf(capture); },
        [](const auto* call) { return call != nullptr; });
}

auto ProgramSet::letterReceiverCallOf(const ast::Expr& call) const -> const ast::Expr* {
    return newestAnswer<const ast::Expr*>(
        m_owners, &call, m_base, nullptr,
        [&](const Program& p) { return p.letterReceiverCallOf(call); },
        [](const auto* found) { return found != nullptr; });
}

auto ProgramSet::defaultedCallOf(const ast::Expr& name) const -> const ast::Expr* {
    return newestAnswer<const ast::Expr*>(
        m_owners, &name, m_base, nullptr, [&](const Program& p) { return p.defaultedCallOf(name); },
        [](const auto* found) { return found != nullptr; });
}

auto ProgramSet::selectedSignatureOf(const ast::Expr& call) const -> const semantic::Signature* {
    return newestAnswer<const semantic::Signature*>(
        m_owners, &call, m_base, nullptr,
        [&](const Program& p) { return p.selectedSignatureOf(call); },
        [](const auto* s) { return s != nullptr; });
}

auto ProgramSet::shownThroughOf(const ast::Expr& call, std::size_t index) const
    -> const std::string* {
    return newestAnswer<const std::string*>(
        m_owners, &call, m_base, nullptr,
        [&](const Program& p) { return p.shownThroughOf(call, index); },
        [](const auto* s) { return s != nullptr; });
}

auto Program::forEachAnsweredNode(const std::function<void(const void*)>& visit) const -> void {
    for (const auto& [node, _] : m_targets) {
        visit(node);
    }
    for (const auto& [node, _] : m_selectedByNode) {
        visit(node);
    }
    for (const auto& [expr, _] : *m_types) {
        visit(expr);
    }
    for (const auto& [call, _] : *m_typeOfAnswers) {
        visit(call);
    }
    for (const auto& [expr, _] : *m_selected) {
        visit(expr);
    }
    for (const auto& [expr, _] : *m_shownThrough) {
        visit(expr);
    }
    for (const auto* pattern : *m_stringPatterns) {
        visit(pattern);
    }
    for (const auto* pattern : *m_formOnlyTypePatterns) {
        visit(pattern);
    }
    for (const auto* pattern : *m_constantPatterns) {
        visit(pattern);
    }
    for (const auto& [pattern, _] : *m_patternConstructors) {
        visit(pattern);
    }
    if (m_analysis) {
        for (const auto& [pattern, _] : m_analysis->checker().typeSelectorPatterns()) {
            visit(pattern);
        }
    } else if (m_typeSelectors) {
        for (const auto& [pattern, _] : *m_typeSelectors) {
            visit(pattern);
        }
    }
    for (const auto& [param, _] : *m_parameterTypes) {
        visit(param);
    }
    for (const auto& [pattern, _] : *m_boundPatternTypes) {
        visit(pattern);
    }
    for (const auto& [clause, _] : *m_clauseTypes) {
        visit(clause);
    }
}

auto Program::typeOf(const ast::Expr& expr) const -> semantic::TypePtr {
    const auto found = m_types->find(&expr);
    return found == m_types->end() ? nullptr : found->second;
}

namespace {

// Could `expr` name a type: `String`, or a path without arguments
// (`App.Models.User`)? Asked before the type map is.
auto mayNameType(const ast::Expr& expr) -> bool {
    const auto* call = std::get_if<ast::DotCall>(&expr.kind);
    return std::holds_alternative<ast::UpperIdentifier>(expr.kind) ||
           (call && call->args.empty() && call->namedArgs.empty() && !call->block);
}

// A checker type `Type<X>`, as the `Type` record of X. `bareName` says it
// was written as one bare name, which can name a trait. `called` says a
// function `make Type<X>` declares is called on it (calledTypeValue).
auto typeRecordOf(const semantic::TypePtr& type, bool bareName, bool called = false)
    -> std::optional<semantic::StructuredType> {
    if (!type) {
        return std::nullopt;
    }
    const auto* named = std::get_if<semantic::NamedType>(&type->kind);
    if (!named || named->name != kex::names::kTypeRecord || named->typeArgs.size() != 1) {
        return std::nullopt;
    }
    // The name written, which reflection on a VALUE cannot tell: a Byte is an
    // Integer at run time, but `to(Byte)` names the narrower type.
    const auto& written = named->typeArgs.front();
    if (std::holds_alternative<semantic::SizedIntType>(written->kind) ||
        std::holds_alternative<semantic::SizedFloatType>(written->kind)) {
        return semantic::StructuredType{semantic::typeToString(written), {}};
    }
    // A trait written as a type name (`Number`) is a bound to the checker,
    // which no value answers better: its name is what a `parse(Number, text)`
    // clause matches.
    if (const auto* bound = std::get_if<semantic::ConstrainedType>(&written->kind);
        bound && bareName) {
        return semantic::StructuredType{bound->traitName, {}};
    }
    if (auto structured = semantic::structuredTypeOf(written)) {
        return structured;
    }
    if (!called || std::holds_alternative<semantic::ConstrainedType>(written->kind)) {
        return std::nullopt;
    }
    // So is one written inside it: `type Komplex = (Number, Number)` names
    // the tuple `(Number, Number)`, which no value of it could tell.
    const std::function<semantic::TypePtr(const semantic::TypePtr&)> traitsByName =
        [&](const semantic::TypePtr& part) -> semantic::TypePtr {
        if (!part) {
            return part;
        }
        if (const auto* nested = std::get_if<semantic::ConstrainedType>(&part->kind)) {
            return semantic::Type::named(nested->traitName);
        }
        // `List.empty` of a `make Type<[A]>`: no value of it says what A is.
        if (std::holds_alternative<semantic::TypeVar>(part->kind) ||
            std::holds_alternative<semantic::UnknownType>(part->kind)) {
            return semantic::Type::named(kex::names::kAnyType);
        }
        return semantic::mapTypeChildren(part, traitsByName);
    };
    return semantic::structuredTypeOf(semantic::mapTypeChildren(written, traitsByName));
}

// A type name the checker typed `Type<X>`, as the `Type` record of X.
auto typeValueFrom(const ast::Expr& expr, const semantic::TypePtr& type, bool called)
    -> std::optional<semantic::StructuredType> {
    if (!mayNameType(expr)) {
        return std::nullopt;
    }
    return typeRecordOf(type, std::holds_alternative<ast::UpperIdentifier>(expr.kind), called);
}

} // namespace

auto Program::typeSelectorOf(const ast::Pattern& pattern) const -> std::string {
    if (m_analysis) {
        const auto record = typeRecordOf(m_analysis->typeSelectorOf(pattern), true);
        return record ? record->name : std::string{};
    }
    if (!m_typeSelectors) {
        return {};
    }
    const auto found = m_typeSelectors->find(&pattern);
    return found == m_typeSelectors->end() ? std::string{} : found->second;
}

auto Program::parameterTypeOf(const ast::Param& param) const -> semantic::TypePtr {
    const auto found = m_parameterTypes->find(&param);
    return found == m_parameterTypes->end() ? nullptr : found->second;
}

auto Program::boundTypeOf(const ast::Pattern& pattern) const -> semantic::TypePtr {
    const auto found = m_boundPatternTypes->find(&pattern);
    return found == m_boundPatternTypes->end() ? nullptr : found->second;
}

auto Program::clauseTypesOf(const ast::FunctionClause& clause) const
    -> const semantic::ClauseTypes* {
    const auto found = m_clauseTypes->find(&clause);
    return found == m_clauseTypes->end() ? nullptr : &found->second;
}

auto Program::typeValueOf(const ast::Expr& expr) const -> std::optional<semantic::StructuredType> {
    return mayNameType(expr) ? typeValueFrom(expr, typeOf(expr), calledTypeValue(expr))
                             : std::nullopt;
}

auto verify(const Program& program) -> std::vector<std::string> {
    std::vector<std::string> problems;
    for (const auto& site : program.callSites()) {
        if (site.kind != TargetKind::Undecided) {
            continue;
        }
        auto problem = std::string(site.expr->location.file) + ":" +
                       std::to_string(site.expr->location.line) + ":" +
                       std::to_string(site.expr->location.column) + ": no target for `" +
                       site.callee + "`";
        // The receiver the checker saw is most of why a call went undecided.
        if (const auto* function = std::get_if<ast::DotCall>(&site.expr->kind);
            function && function->receiver) {
            if (const auto type = program.typeOf(*function->receiver)) {
                problem += " on " + semantic::typeToString(type);
            }
        }
        problems.push_back(std::move(problem));
    }
    return problems;
}

} // namespace kex::hir

namespace kex::hir {

// The newest program that checked the block answers; the base last.
auto ProgramSet::inheritedDefaultsOf(const ast::MakeDef& make) const
    -> const std::vector<semantic::InheritedDefault>* {
    for (auto program = m_programs.rbegin(); program != m_programs.rend(); ++program) {
        if (const auto* inherited = (*program)->inheritedDefaultsOf(make)) {
            return inherited;
        }
    }
    return m_base ? m_base->inheritedDefaultsOf(make) : nullptr;
}

auto ProgramSet::inseparableOverloadsOf(const ast::FunctionDef& function) const
    -> const semantic::InseparableOverloads::mapped_type* {
    for (auto program = m_programs.rbegin(); program != m_programs.rend(); ++program) {
        if (const auto* overloads = (*program)->inseparableOverloadsOf(function)) {
            return overloads;
        }
    }
    return m_base ? m_base->inseparableOverloadsOf(function) : nullptr;
}

auto ProgramSet::rivalsOf(const ast::FunctionDef& function) const
    -> const semantic::RivalFunctions::mapped_type* {
    for (auto program = m_programs.rbegin(); program != m_programs.rend(); ++program) {
        if (const auto* rivals = (*program)->rivalsOf(function)) {
            return rivals;
        }
    }
    return m_base ? m_base->rivalsOf(function) : nullptr;
}

auto ProgramSet::valueTestOf(const ast::TypeExpr& type) const -> semantic::ValueTestPtr {
    for (auto program = m_programs.rbegin(); program != m_programs.rend(); ++program) {
        if (auto test = (*program)->valueTestOf(type)) {
            return test;
        }
    }
    return m_base ? m_base->valueTestOf(type) : nullptr;
}

auto ProgramSet::makeTargetsOf(const ast::MakeDef& make) const -> const std::vector<std::string>* {
    for (auto program = m_programs.rbegin(); program != m_programs.rend(); ++program) {
        if (const auto* targets = (*program)->makeTargetsOf(make)) {
            return targets;
        }
    }
    return m_base ? m_base->makeTargetsOf(make) : nullptr;
}

auto ProgramSet::takesTrait(const ast::Param& param) const -> bool {
    for (auto program = m_programs.rbegin(); program != m_programs.rend(); ++program) {
        if ((*program)->takesTrait(param)) {
            return true;
        }
    }
    return m_base && m_base->takesTrait(param);
}

auto ProgramSet::destructuresString(const ast::Pattern& pattern) const -> bool {
    for (auto program = m_programs.rbegin(); program != m_programs.rend(); ++program) {
        if ((*program)->destructuresString(pattern)) {
            return true;
        }
    }
    return m_base && m_base->destructuresString(pattern);
}

auto ProgramSet::matchesConstant(const ast::Pattern& pattern) const -> bool {
    for (auto program = m_programs.rbegin(); program != m_programs.rend(); ++program) {
        if ((*program)->matchesConstant(pattern)) {
            return true;
        }
    }
    return m_base && m_base->matchesConstant(pattern);
}

auto ProgramSet::testsFormOnly(const ast::Pattern& pattern) const -> bool {
    for (auto program = m_programs.rbegin(); program != m_programs.rend(); ++program) {
        if ((*program)->testsFormOnly(pattern)) {
            return true;
        }
    }
    return m_base && m_base->testsFormOnly(pattern);
}

auto ProgramSet::typeSelectorOf(const ast::Pattern& pattern) const -> std::string {
    return newestAnswer<std::string>(
        m_owners, &pattern, m_base, std::string{},
        [&](const Program& p) { return p.typeSelectorOf(pattern); },
        [](const std::string& name) { return !name.empty(); });
}

auto ProgramSet::patternConstructorOf(const ast::Pattern& pattern) const -> std::string {
    return newestAnswer<std::string>(
        m_owners, &pattern, m_base, std::string{},
        [&](const Program& p) { return p.patternConstructorOf(pattern); },
        [](const std::string& type) { return !type.empty(); });
}

auto ProgramSet::parameterTypeOf(const ast::Param& param) const -> semantic::TypePtr {
    return newestAnswer<semantic::TypePtr>(
        m_owners, &param, m_base, nullptr,
        [&](const Program& p) { return p.parameterTypeOf(param); },
        [](const semantic::TypePtr& t) { return t != nullptr; });
}

auto ProgramSet::boundTypeOf(const ast::Pattern& pattern) const -> semantic::TypePtr {
    return newestAnswer<semantic::TypePtr>(
        m_owners, &pattern, m_base, nullptr,
        [&](const Program& p) { return p.boundTypeOf(pattern); },
        [](const semantic::TypePtr& t) { return t != nullptr; });
}

auto ProgramSet::clauseTypesOf(const ast::FunctionClause& clause) const
    -> const semantic::ClauseTypes* {
    return newestAnswer<const semantic::ClauseTypes*>(
        m_owners, &clause, m_base, nullptr,
        [&](const Program& p) { return p.clauseTypesOf(clause); },
        [](const semantic::ClauseTypes* types) { return types != nullptr; });
}

} // namespace kex::hir
